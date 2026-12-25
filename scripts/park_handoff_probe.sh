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
#   readline-gomaxprocs1 (Task B8): examples/park_readline.goo at GOMAXPROCS=1
#          with stdin from a FIFO that stays open and empty. Goroutine R
#          waits in os.ReadLine (read(2)) between enter and exit; goroutine C
#          counts to 1000. Main must print 1000 and the process must end with
#          exit 0 while R still waits, within `timeout 3` (Review Focus 4, 5).
#   readline-eof (Task B8): the same program with stdin from /dev/null: R
#          takes the EOF path, which also calls the exit. Prints 1000, exit 0.
#   readline-slow (Task B8 fix round): stdin is a pipe whose writer sleeps
#          200 ms between parts of one line. ReadLine returns the joined line
#          and other goroutines tick at least 3 times during the wait.
#   readline-two: two goroutines read a pipe of 100 lines. Together they get
#          each line exactly once. The row repeats 30 runs (a race shows in
#          some runs only).
#   readline-many (F2): 300 goroutines call ReadLine on an empty open FIFO at
#          GOMAXPROCS=1, and then a writer sends 300 lines and closes. Each
#          goroutine gets exactly one line, and the exit status is 0. A waiter
#          for the stdin lock parks and holds no OS thread, so the A4 stop at
#          GOO_MAX_THREADS does not fire.
#   readline-sticky-eof: stdin gives "abc", one read of 0 bytes (what Ctrl-D
#          does on a terminal), then no input. The third ReadLine call
#          returns EOF at once (sticky EOF). A missing python3 is
#          a FAIL, never a skip.
#   retire GOMAXPROCS=2: after the blocked reads return, the spare threads
#          retire within 300 ms (Threads: <= GOMAXPROCS + 2), and
#          goo_scheduler_shutdown returns within 1 s. Exit 0 and the OK line.
#   retire-cycles GOMAXPROCS=2: 80 cycles of one foreign call and one spare
#          that retires. VmSize at cycle 80 is at most 1 MB above VmSize at
#          cycle 10, so a retired spare gives back its 64 KB alternate signal
#          stack (F1 of the Phase B whole-branch review). The row takes about
#          11 s, so its timeout is CYCLES_TIMEOUT.
#
# TEETH. --self-test:
#   (a) control: the pipe row on the tracked runtime is GREEN.
#   (b) mutant NO_HANDOFF (scripts/park_mutant.sh): both signature lines,
#       `void goo_sched_enter_blocking(void) {` and
#       `void goo_sched_exit_blocking(void) {`, become `{ return;` (count 2).
#       The pipe row must be RED by its timeout, and park_readline relinked
#       with GOO_RUNTIME on that archive must make readline-gomaxprocs1 RED
#       by its timeout.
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
#   (g) mutant NO_STICKY_EOF (src/runtime/io.c): read(2) returning 0 does not
#       set the end-of-file flag, so the second os.ReadLine after Ctrl-D reads
#       again and waits. The readline-sticky-eof row must be RED by its timeout.
#   (h) mutant DOUBLE_READ (src/runtime/io.c): the stdin gmutex lock and unlock are removed. The
#       readline-two row, which repeats up to 300 runs, must be RED.
#   (i) mutant NO_MUNMAP: the retiring worker does not unmap its alternate
#       signal stack. The retire-cycles row must be RED with "VmSize grew".
#   A comment-only control archive through the same mutant pipeline must
#   pass the pipe, retire, retire-cycles, bound-push and bound-holder rows, or a broken pipeline would turn (b) and
#   (d) red and read as success.
set -u

PROBE="park-handoff-probe"
# Under Bazel this script runs as <runfiles>/_main/tests/probes/<target>, so
# the directory of $0 is not the tree: the runfiles root is.
if [ -n "${TEST_SRCDIR:-}" ]; then ROOT="$TEST_SRCDIR/${TEST_WORKSPACE:-_main}"; else ROOT="$(cd "$(dirname "$0")/.." && pwd)"; fi
cd "$ROOT" || exit 1

CC_="${CC_PROBE:-gcc}"
CSTD="${CSTD_PROBE:--std=c23}"
RUNTIME_LIB="${RUNTIME_LIB_PROBE:-lib/libgoo_runtime.a}"
# shellcheck source=scripts/strip_asan_notice.sh
. "$ROOT/scripts/strip_asan_notice.sh" || exit 2
TEST_SRC="tests/concurrency/park_handoff_stress.c"
READLINE_SRC="examples/park_readline.goo"
COMPILER_="${COMPILER_PROBE:-${COMPILER:-bin/goo}}"
ROW_TIMEOUT=20
CYCLES_TIMEOUT=60   # the retire-cycles row makes 80 cycles of about 150 ms
DOUBLE_RUNS_MAX=300   # bound for the DOUBLE_READ mutant
TWO_RUNS_MAX=30   # the readline-two row repeats: a race shows in some runs only
BOUND_MSG="fatal error: runtime: too many goroutines in blocking calls"
# ASan gives each thread an alternate signal stack, and the runtime maps its own
# only if the thread has none. The retire-cycles row measures the runtime's.
export ASAN_OPTIONS="${ASAN_OPTIONS:+$ASAN_OPTIONS:}use_sigaltstack=0"

WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT

build_with() {  # $1 = runtime archive, $2 = out
    # shellcheck disable=SC2086
    $CC_ $CSTD -D_GNU_SOURCE -Iinclude -I. "$TEST_SRC" "$1" -lpthread -lm -o "$2" 2>"$WORK/cc.err"
}

# build_readline <runtime archive> <out>: 0 linked.
build_readline() {
    GOO_RUNTIME="$1" $COMPILER_ -o "$2" "${3:-$READLINE_SRC}" >"$WORK/goo.err" 2>&1
}

# judge_readline <binary> <shape> <timeout>: 0 GREEN, 1 RED. stdin is an open
# empty FIFO (readline-gomaxprocs1) or /dev/null (readline-eof).
judge_readline() {
    local bin="$1" shape="$2" t="$3" rc holder=""
    if [ "$shape" = "readline-gomaxprocs1" ]; then
        rm -f "$WORK/fifo"; mkfifo "$WORK/fifo"
        sleep 30 > "$WORK/fifo" &
        holder=$!
        GOMAXPROCS=1 timeout "$t" "$bin" < "$WORK/fifo" >"$WORK/run.out" 2>"$WORK/run.err"
        rc=$?
        kill "$holder" 2>/dev/null; wait "$holder" 2>/dev/null
    else
        GOMAXPROCS=1 timeout "$t" "$bin" < /dev/null >"$WORK/run.out" 2>"$WORK/run.err"
        rc=$?
    fi
    if [ "$rc" -eq 124 ]; then
        echo "$shape GOMAXPROCS=1 timed out after $t s"
        return 1
    fi
    if [ "$rc" -ne 0 ]; then
        echo "$shape GOMAXPROCS=1 exit $rc: $(head -n 1 "$WORK/run.err")"
        return 1
    fi
    if [ "$(cat "$WORK/run.out")" != "1000" ]; then
        echo "$shape GOMAXPROCS=1 exit 0, but stdout is not 1000: $(head -c 100 "$WORK/run.out")"
        return 1
    fi
    return 0
}

# judge_slow <binary> <timeout>: 0 GREEN, 1 RED. Stdin is a pipe whose writer
# sleeps 200 ms between parts of one line; other goroutines must run meanwhile.
judge_slow() {
    local bin="$1" t="$2" rc
    GOMAXPROCS=1 timeout "$t" "$bin" < <(printf 'hel'; sleep 0.2; printf 'lo wor'; sleep 0.2; printf 'ld\n') \
        >"$WORK/run.out" 2>"$WORK/run.err"
    rc=$?
    if [ "$rc" -eq 124 ]; then echo "readline-slow timed out after $t s"; return 1; fi
    if [ "$rc" -ne 0 ]; then echo "readline-slow exit $rc: $(head -n 1 "$WORK/run.err")"; return 1; fi
    if [ "$(cat "$WORK/run.out")" != "$(printf 'line=hello world\nticks ok')" ]; then
        echo "readline-slow stdout is wrong: $(head -c 100 "$WORK/run.out" | tr '\n' '|')"
        return 1
    fi
    return 0
}

# judge_two <binary> <timeout>: 0 GREEN, 1 RED. Two readers share a pipe with
# 100 lines; the sorted output must be 1..100, each line exactly once.
judge_two() {
    local bin="$1" t="$2" rc
    GOMAXPROCS=4 timeout "$t" "$bin" < <(seq 1 100) >"$WORK/run.out" 2>"$WORK/run.err"
    rc=$?
    if [ "$rc" -eq 124 ]; then echo "readline-two timed out after $t s"; return 1; fi
    if [ "$rc" -ne 0 ]; then echo "readline-two exit $rc: $(head -n 1 "$WORK/run.err")"; return 1; fi
    if ! sort -n "$WORK/run.out" | cmp -s - <(seq 1 100); then
        echo "readline-two: a line is lost or duplicated ($(wc -l < "$WORK/run.out") lines out)"
        return 1
    fi
    return 0
}

# judge_two_repeat <binary> <max runs>: 0 GREEN after every run, 1 RED at the
# first bad run. Sets TWO_RUNS to the number of runs made.
judge_two_repeat() {
    local bin="$1" max="$2" i
    TWO_RUNS=0
    for ((i = 1; i <= max; i++)); do
        TWO_RUNS=$i
        judge_two "$bin" 10 || return 1
    done
    return 0
}

# judge_many <binary> <timeout>: 0 GREEN, 1 RED. 300 goroutines call ReadLine
# on an open empty FIFO at GOMAXPROCS=1. After the readers are parked, a writer
# sends 300 lines and closes. Each goroutine gets exactly one line: the sorted
# output is 1..300, and the exit status is 0.
judge_many() {
    local bin="$1" t="$2" rc holder
    rm -f "$WORK/fifo_many"; mkfifo "$WORK/fifo_many"
    # The writer opens the FIFO first, so the reader's open does not block,
    # and it waits 1 s for the goroutines to reach their ReadLine call.
    { sleep 1; seq 1 300; } > "$WORK/fifo_many" &
    holder=$!
    GOMAXPROCS=1 timeout "$t" "$bin" < "$WORK/fifo_many" >"$WORK/run.out" 2>"$WORK/run.err"
    rc=$?
    kill "$holder" 2>/dev/null; wait "$holder" 2>/dev/null
    if [ "$rc" -eq 124 ]; then echo "readline-many timed out after $t s"; return 1; fi
    if [ "$rc" -ne 0 ]; then echo "readline-many exit $rc: $(head -n 1 "$WORK/run.err")"; return 1; fi
    if ! sort -n "$WORK/run.out" | cmp -s - <(seq 1 300); then
        echo "readline-many: a line is lost or duplicated ($(wc -l < "$WORK/run.out") lines out)"
        return 1
    fi
    return 0
}

# judge_sticky_eof <binary> <timeout>: 0 GREEN, 1 RED. A missing
# python3 is RED: the row never passes silently.
judge_sticky_eof() {
    local bin="$1" t="$2" out
    if ! command -v python3 >/dev/null 2>&1; then
        echo "readline-sticky-eof needs python3, which is missing (FAIL, not skip)"
        return 1
    fi
    if ! out="$(python3 -I scripts/park_readline_sticky_eof.py "$bin" "$t" 2>&1)"; then
        echo "readline-sticky-eof: $out"
        return 1
    fi
    return 0
}

# judge <binary> <shape> <timeout>: 0 GREEN, 1 RED. On RED prints the reason.
judge() {
    local bin="$1" shape="$2" t="$3" n rc
    case "$shape" in pipe) n=1 ;; *) n=2 ;; esac
    GOMAXPROCS="$n" timeout "$t" "$bin" "$shape" >"$WORK/run.out" 2>"$WORK/run.err"
    rc=$?
    strip_asan_notice "$WORK/run.err"
    if [ "$rc" -eq 124 ]; then
        # The first line of stderr tells a slow stop from a lost wake.
        echo "$shape GOMAXPROCS=$n timed out after $t s; stderr: $(head -n 1 "$WORK/run.err")"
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
    # The io.c control and DOUBLE_READ both wait between the read and the update of
    # the buffer position, so two readers with no lock take the same line. A run stays
    # green only when the second reader waits in read(2) while the first one takes the
    # whole input (11 of 30 runs). With no such wait, the race needed up to 126 runs,
    # and one asan job of CI missed it in 300 (2026-12-25).
    WINDOW_SED='s|^        g_stdin_pos += take;|        (void)usleep(1000); g_stdin_pos += take; /* window */|'
    IOCTL_SED='s|^int goo_os_read_line(goo_string_t\* out) {|& /* io control */|; '"$WINDOW_SED"
    NOSTICKY_SED='s|^        g_stdin_eof = 1;|        g_stdin_eof = 0; /* NO_STICKY_EOF mutant */|'
    DOUBLE_SED='s|^    goo_gmutex_lock(lock);|    (void)lock; /* DOUBLE_READ mutant */|; s|^    goo_gmutex_unlock(lock);|    (void)lock; /* DOUBLE_READ mutant */|; '"$WINDOW_SED"
    NOMUNMAP_SED='s|^    if (munmap(tls->altstack, tls->altstack_size) != 0) {|    if (0) { /* NO_MUNMAP mutant */|'
    NOSTOP_SED='s|sched_fatal("fatal error: runtime: too many goroutines in blocking calls");|(void)0; /* NO_STOP mutant */|'

    # mutant_bin <label> <sed> <count> <out-binary> [source]: 0 built, 1 not
    # built. The source defaults to src/runtime/concurrency.c.
    mutant_bin() {
        local label="$1" expr="$2" count="$3" out="$4" src="${5:-src/runtime/concurrency.c}" st
        bash scripts/park_mutant.sh "$src" "$expr" "$count" "$WORK/$label.a" \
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

    echo "--- control: a comment-only mutant archive, pipe, retire, retire-cycles, bound-push and bound-holder -> MUST be GREEN ---"
    ctl_ok=1
    if mutant_bin control "$CTL_SED" 1 "$WORK/mctl"; then
        for shape in pipe retire retire-cycles bound-push bound-holder; do
            tmo="$ROW_TIMEOUT"
            if [ "$shape" = retire-cycles ]; then tmo="$CYCLES_TIMEOUT"; fi
            if msg="$(judge "$WORK/mctl" "$shape" "$tmo")"; then
                echo "    ok: $shape $(cat "$WORK/run.out")"
            else
                echo "  CONTROL FAILED — the pipeline is broken, not the tree. $msg"; rc=1; ctl_ok=0
            fi
        done
        if build_readline "$WORK/control.a" "$WORK/mctl_rl" &&
            msg="$(judge_readline "$WORK/mctl_rl" readline-gomaxprocs1 3)"; then
            echo "    ok: readline-gomaxprocs1 $(cat "$WORK/run.out")"
        else
            echo "  CONTROL FAILED on readline-gomaxprocs1 — the pipeline is broken. ${msg:-}"
            sed 's/^/    /' "$WORK/goo.err"; rc=1; ctl_ok=0
        fi
    else
        rc=1; ctl_ok=0
    fi
    echo "--- control: a comment-only mutant of src/runtime/io.c, readline-slow, -two and -tty -> MUST be GREEN ---"
    if mutant_bin ioctl "$IOCTL_SED" 2 "$WORK/mioc" src/runtime/io.c &&
        build_readline "$WORK/ioctl.a" "$WORK/mioc_slow" examples/park_readline_slow.goo &&
        build_readline "$WORK/ioctl.a" "$WORK/mioc_two" examples/park_readline_two.goo &&
        build_readline "$WORK/ioctl.a" "$WORK/mioc_eof" examples/park_readline_eof.goo; then
        if msg="$(judge_slow "$WORK/mioc_slow" 10)" && judge_two_repeat "$WORK/mioc_two" 10 >"$WORK/two.msg" &&
            msg="$(judge_sticky_eof "$WORK/mioc_eof" 5)"; then
            echo "    ok: readline-slow, readline-two (10 runs), readline-sticky-eof"
        else
            echo "  CONTROL FAILED on the io.c rows — the pipeline is broken. ${msg:-} $(cat "$WORK/two.msg")"; rc=1; ctl_ok=0
        fi
    else
        echo "  CONTROL io.c NOT BUILT"; sed 's/^/    /' "$WORK/goo.err" 2>/dev/null; rc=1; ctl_ok=0
    fi

    if [ "$ctl_ok" -eq 1 ]; then
        echo "--- (b) NO_HANDOFF: enter and exit return at once -> pipe MUST time out ---"
        if mutant_bin nohandoff "$NOHANDOFF_SED" 2 "$WORK/mnoh"; then
            msg="$(judge "$WORK/mnoh" pipe 10)" && stayed=1 || stayed=0
            if [ "$stayed" -eq 1 ]; then echo "  NO_HANDOFF STAYED GREEN"; rc=1
            elif printf '%s' "$msg" | grep -q 'timed out'; then echo "    ok: $msg"
            else echo "  NO_HANDOFF RED FOR THE WRONG REASON: $msg"; rc=1; fi
            if build_readline "$WORK/nohandoff.a" "$WORK/mnoh_rl"; then
                msg="$(judge_readline "$WORK/mnoh_rl" readline-gomaxprocs1 3)" && stayed=1 || stayed=0
                if [ "$stayed" -eq 1 ]; then echo "  NO_HANDOFF STAYED GREEN on readline-gomaxprocs1"; rc=1
                elif printf '%s' "$msg" | grep -q 'timed out'; then echo "    ok: $msg"
                else echo "  NO_HANDOFF RED FOR THE WRONG REASON on readline-gomaxprocs1: $msg"; rc=1; fi
            else
                echo "  NO_HANDOFF park_readline NOT LINKED"; sed 's/^/    /' "$WORK/goo.err"; rc=1
            fi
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

        echo "--- (i) NO_MUNMAP: a retired spare keeps its alternate signal stack -> retire-cycles MUST be RED by VmSize ---"
        if mutant_bin nomunmap "$NOMUNMAP_SED" 1 "$WORK/mnom"; then
            msg="$(judge "$WORK/mnom" retire-cycles "$CYCLES_TIMEOUT")" && stayed=1 || stayed=0
            if [ "$stayed" -eq 1 ]; then echo "  NO_MUNMAP STAYED GREEN"; rc=1
            elif grep -q 'VmSize grew' "$WORK/run.err"; then
                echo "    ok: $msg ($(grep -m1 '^park_handoff_stress: VmSize' "$WORK/run.err"))"
            else echo "  NO_MUNMAP RED FOR THE WRONG REASON: $msg"; rc=1; fi
        else
            rc=1
        fi

        echo "--- (e) OLD_STOP: the stop count with no holder term -> bound-holder MUST stop (the A4 message, or the stop check) ---"
        if mutant_bin oldstop "$OLDSTOP_SED" 1 "$WORK/mold"; then
            msg="$(judge "$WORK/mold" bound-holder "$ROW_TIMEOUT")" && stayed=1 || stayed=0
            if [ "$stayed" -eq 1 ]; then echo "  OLD_STOP STAYED GREEN"; rc=1
            elif grep -q 'dumped core' "$WORK/run.err"; then
                echo "  OLD_STOP CALLED THE HOST CRASH HANDLER: the abort can wait for its lock, and the row then times out"; rc=1
            elif printf '%s' "$msg" | grep -q 'exit 2' && grep -qxF "$BOUND_MSG" "$WORK/run.err"; then
                echo "    ok: $msg"
            elif printf '%s' "$msg" | grep -q 'exit 134' && grep -qF 'ASSERT FAILED: g_scheduler->nblocking == g_scheduler->nthreads' "$WORK/run.err"; then
                echo "    ok: $msg"
            else echo "  OLD_STOP RED FOR THE WRONG REASON: $msg"; rc=1; fi
        else
            rc=1
        fi

        echo "--- (g) NO_STICKY_EOF: the second read after EOF reads again -> readline-sticky-eof MUST be RED by its timeout ---"
        if mutant_bin nosticky "$NOSTICKY_SED" 1 "$WORK/mnst" src/runtime/io.c &&
            build_readline "$WORK/nosticky.a" "$WORK/mnst_rl" examples/park_readline_eof.goo; then
            msg="$(judge_sticky_eof "$WORK/mnst_rl" 5)" && stayed=1 || stayed=0
            if [ "$stayed" -eq 1 ]; then echo "  NO_STICKY_EOF STAYED GREEN"; rc=1
            elif printf '%s' "$msg" | grep -q 'timed out'; then echo "    ok: $msg"
            else echo "  NO_STICKY_EOF RED FOR THE WRONG REASON: $msg"; rc=1; fi
        else
            echo "  NO_STICKY_EOF NOT BUILT"; sed 's/^/    /' "$WORK/goo.err" 2>/dev/null; rc=1
        fi

        echo "--- (h) DOUBLE_READ: the stdin lock is removed -> readline-two MUST be RED within $DOUBLE_RUNS_MAX runs ---"
        if mutant_bin doubleread "$DOUBLE_SED" 3 "$WORK/mdbl" src/runtime/io.c &&
            build_readline "$WORK/doubleread.a" "$WORK/mdbl_rl" examples/park_readline_two.goo; then
            judge_two_repeat "$WORK/mdbl_rl" "$DOUBLE_RUNS_MAX" >"$WORK/two.msg" && stayed=1 || stayed=0
            if [ "$stayed" -eq 1 ]; then echo "  DOUBLE_READ STAYED GREEN in $TWO_RUNS runs"; rc=1
            else echo "    ok: RED at run $TWO_RUNS of $DOUBLE_RUNS_MAX: $(cat "$WORK/two.msg")"; fi
        else
            echo "  DOUBLE_READ NOT BUILT"; sed 's/^/    /' "$WORK/goo.err" 2>/dev/null; rc=1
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
        echo "$SELF: PASS (control green; the hang fault, the NO_HANDOFF, NO_RETIRE, NO_MUNMAP, OLD_STOP, NO_STOP, NO_STICKY_EOF and DOUBLE_READ mutants each turn their row red, and their comment-only control stays green)"
    else
        echo "$SELF: FAIL (see above)"
    fi
    exit "$rc"
fi

BIN="$WORK/park_handoff_stress"
if ! build_with "$RUNTIME_LIB" "$BIN"; then
    echo "$PROBE: FAIL ($TEST_SRC did not build against $RUNTIME_LIB)"
    sed 's/^/    /' "$WORK/cc.err"
    exit 1
fi
RL_BIN="$WORK/park_readline"
if ! build_readline "$RUNTIME_LIB" "$RL_BIN"; then
    echo "$PROBE: FAIL ($READLINE_SRC did not build)"
    sed 's/^/    /' "$WORK/goo.err"
    exit 1
fi
for shape in readline-gomaxprocs1 readline-eof; do
    if ! msg="$(judge_readline "$RL_BIN" "$shape" 3)"; then
        echo "$PROBE: FAIL ($msg)"
        exit 1
    fi
    echo "    ok: $shape"
done
for row in slow two eof many; do
    if ! build_readline "$RUNTIME_LIB" "$WORK/park_readline_$row" "examples/park_readline_$row.goo"; then
        echo "$PROBE: FAIL (examples/park_readline_$row.goo did not build)"
        sed 's/^/    /' "$WORK/goo.err"
        exit 1
    fi
done
if ! msg="$(judge_slow "$WORK/park_readline_slow" 10)"; then
    echo "$PROBE: FAIL ($msg)"; exit 1
fi
echo "    ok: readline-slow"
# No command substitution: TWO_RUNS must reach this shell.
if ! judge_two_repeat "$WORK/park_readline_two" "$TWO_RUNS_MAX" >"$WORK/two.msg"; then
    echo "$PROBE: FAIL ($(cat "$WORK/two.msg"), run $TWO_RUNS of $TWO_RUNS_MAX)"; exit 1
fi
echo "    ok: readline-two ($TWO_RUNS runs)"
if ! msg="$(judge_many "$WORK/park_readline_many" 20)"; then
    echo "$PROBE: FAIL ($msg)"; exit 1
fi
echo "    ok: readline-many"
if ! msg="$(judge_sticky_eof "$WORK/park_readline_eof" 5)"; then
    echo "$PROBE: FAIL ($msg)"; exit 1
fi
echo "    ok: readline-sticky-eof"
for shape in pipe bound bound-push bound-holder retire retire-cycles; do
    tmo="$ROW_TIMEOUT"
    if [ "$shape" = retire-cycles ]; then tmo="$CYCLES_TIMEOUT"; fi
    if ! msg="$(judge "$BIN" "$shape" "$tmo")"; then
        echo "$PROBE: FAIL ($msg)"
        exit 1
    fi
    echo "    ok: $shape$( [ "$shape" = retire ] && printf ' (%s)' "$(grep -m1 '^park_handoff_stress: \(threads\|VmSize\)' "$WORK/run.err")")"
done
echo "$PROBE: PASS (os.ReadLine at GOMAXPROCS=1 holds no worker and main exits while it waits, and at EOF; pipe at GOMAXPROCS=1 hands the token off; bound and bound-push stop with the A4 message and exit 2; bound-holder does not stop; retire drops to GOMAXPROCS + 2 threads and shuts down within 1 s; retire-cycles keeps VmSize within 1 MB over 70 retires)"
exit 0
