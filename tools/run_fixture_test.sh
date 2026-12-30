#!/usr/bin/env bash
# The run test of goo_fixture_test (tools/goo_fixture.bzl): read the result of
# a build action (tools/build_fixture.sh) and check it.
#
#   run_fixture_test.sh --bin B --compile-stderr E --compile-exit X
#       [--expected FILE] [--exit N] [--stdout-contains S] [--stderr-contains S]
#       [--stderr-ignorecase] [--reject | --accept] [--run-args 'A B'] [--timeout SECONDS]
#       [--max-error-lines N] [--exit-file F] [--stderr-contains-file F] [--env-file F]
#       [--test-times]
#   run_fixture_test.sh --self-test
#
# The three -file options read a sidecar of the golden corpus AT RUN TIME
# (Starlark cannot read a file at load time), with the semantics of
# scripts/run_golden.sh and scripts/run_golden_reject.sh:
#   --exit-file F             F holds the expected exit status. Whitespace is
#                             stripped. A file that is not all digits fails and
#                             the message names F. Exit 124 is always a timeout
#                             and is never compared with F.
#   --stderr-contains-file F  F holds the substring (the whole file, one line by
#                             contract). An empty or whitespace-only F fails:
#                             grep -F with an empty pattern matches anything.
#   --env-file F              F holds KEY=VAL lines. They are exported for the
#                             run of the binary only, never for this script.
#
# --test-times is for a program that runs tests with testing.T. The line of a failed
# test has its measured time, "--- FAIL: TestX (0.01s)", so a slow computer
# gives another output. The option compares that time as 0.00s. Each other byte
# stays exact, also the format of the time. An expected file with such a line
# needs the option, because without it the test is red only on a slow run.
#
# The test never sees the compiler. It sees the built binary, so a compiler
# change that leaves the binary byte-identical leaves this verdict cached.
#
# Checks, in the order of the Make recipes (scripts/run_golden.sh, and the
# golden recipes of the Makefile):
#   - run mode: the compile exit is 0, the binary exists, it runs inside the
#     timeout, stdout equals --expected BYTE FOR BYTE (diff -u, not a command
#     substitution that drops trailing newlines), the exit status is --exit
#     (default 0), and the --stdout-contains and --stderr-contains strings
#     appear.
#   - reject mode: the compile exit is NOT 0, no binary was written, stderr has
#     neither "Module verification failed" nor "LLVM ERROR" (invalid IR that
#     reached the verifier), and stderr holds --stderr-contains.
#   - accept mode: the compile must SUCCEED, and the binary is not run. It is
#     the accept side of a reject probe: without it, a compiler that rejects
#     every program passes every reject probe. It takes no other assertion.
#
# Exit: 0 pass, 1 the check failed, 2 the harness was misused.
set -uo pipefail

# --self-test: prove each check of this runner can fail. The runner guards 795
# fixtures, so a check that cannot go red would hide a regression in all of
# them. A shell script is the fake fixture binary, and the build outputs are
# written by hand, so no compiler is needed. The environment is scrubbed: a
# variable from the caller (GOO_ARC_POISON, FOO) must not change a verdict.
if [ "${1:-}" = "--self-test" ]; then
    SELF="run-fixture-test --self-test"
    if [ -z "${RFT_SELFTEST_CLEAN:-}" ]; then
        exec env -i PATH=/usr/bin:/bin TMPDIR="${TMPDIR:-/tmp}" RFT_SELFTEST_CLEAN=1 \
            bash "$0" --self-test
    fi
    W="$(mktemp -d)"; trap 'rm -rf "$W"' EXIT
    bad_self=0; rows=0

    # case_dir NAME BODY: a fake binary whose body is BODY, a compile exit of 0,
    # an empty compile stderr. Echoes nothing, sets $d.
    case_dir() {
        d="$W/$1"; rm -rf "$d"; mkdir -p "$d"
        printf '#!/bin/sh\n%s\n' "$2" > "$d/t.bin"; chmod +x "$d/t.bin"
        : > "$d/t.compile_stderr"; printf '0\n' > "$d/t.compile_exit"
    }
    # run_rft DIR ARGS...: run the runner on DIR; sets $got (exit) and $W/out.
    run_rft() {
        local dir="$1"; shift
        bash "$0" --bin "$dir/t.bin" --compile-stderr "$dir/t.compile_stderr" \
            --compile-exit "$dir/t.compile_exit" "$@" > "$W/out" 2>&1
        got=$?
    }
    # row NAME WANT_EXIT WANT_TEXT: check the last run_rft.
    row() {
        rows=$((rows + 1))
        if [ "$got" != "$2" ]; then
            echo "$SELF: FAIL ($1: exit $got, wanted $2)"; sed 's/^/        /' "$W/out"
            bad_self=1; return
        fi
        if [ -n "$3" ] && ! grep -qF -- "$3" "$W/out"; then
            echo "$SELF: FAIL ($1: output lacks '$3')"; sed 's/^/        /' "$W/out"
            bad_self=1; return
        fi
        echo "    ok: $1"
    }

    # CONTROL. Without a green row, a broken harness turns every row red and
    # reads as many successes.
    case_dir control 'echo hi'; printf 'hi\n' > "$d/exp"
    run_rft "$d" --expected "$d/exp"
    row "control: matching output passes" 0 "PASS"

    case_dir mismatch 'echo hi'; printf 'no\n' > "$d/exp"
    run_rft "$d" --expected "$d/exp"
    row "wrong stdout fails" 1 "output mismatch"

    case_dir cause 'echo "the cause" >&2; exit 3'
    run_rft "$d" --exit 0
    row "a failed run shows the stderr of the program" 1 "the cause"

    # The comparison is byte for byte. Make's $(cat) drops trailing newlines
    # on both sides, and this runner does not: an expected file must end in
    # the final newline of the program output.
    case_dir nl_strict 'echo hi'; printf 'hi' > "$d/exp"
    run_rft "$d" --expected "$d/exp"
    row "trailing newline: a missing final newline in the expected file fails" 1 "output mismatch"

    case_dir nl_extra 'printf "hi\n\n"'; printf 'hi\n' > "$d/exp"
    run_rft "$d" --expected "$d/exp"
    row "trailing newline: an extra final newline in the output fails" 1 "output mismatch"

    # --exit-file
    case_dir exit_ok 'echo hi; exit 7'; printf 'hi\n' > "$d/exp"; printf '7\n' > "$d/x"
    run_rft "$d" --expected "$d/exp" --exit-file "$d/x"
    row "--exit-file: a matching status passes" 0 "PASS"

    case_dir exit_crlf 'exit 7'; printf '7\r\n' > "$d/x"
    run_rft "$d" --exit-file "$d/x"
    row "--exit-file: CRLF and spaces are stripped" 0 "PASS"

    case_dir exit_bad 'echo hi; exit 0'; printf 'hi\n' > "$d/exp"; printf '7\n' > "$d/x"
    run_rft "$d" --expected "$d/exp" --exit-file "$d/x"
    row "--exit-file: a wrong status fails" 1 "exit 0, wanted 7"

    case_dir exit_malformed 'exit 0'; printf 'seven\n' > "$d/x"
    run_rft "$d" --exit-file "$d/x"
    row "--exit-file: a malformed file fails and names the file" 1 "$d/x"

    case_dir exit_empty 'exit 0'; : > "$d/x"
    run_rft "$d" --exit-file "$d/x"
    row "--exit-file: an empty file fails" 1 "malformed"

    # exit 124 is a timeout, never a status to compare. The .exit file says
    # 124 here and it must still fail.
    case_dir exit_124 'exit 124'; printf '124\n' > "$d/x"
    run_rft "$d" --exit-file "$d/x"
    row "--exit-file: 124 is a timeout even when the file says 124" 1 "timeout"

    # --stderr-contains-file
    case_dir serr_ok 'echo oops >&2'; printf 'oops\n' > "$d/s"
    run_rft "$d" --stderr-contains-file "$d/s"
    row "--stderr-contains-file: a present substring passes" 0 "PASS"

    case_dir serr_miss 'echo oops >&2'; printf 'never\n' > "$d/s"
    run_rft "$d" --stderr-contains-file "$d/s"
    row "--stderr-contains-file: a missing substring fails" 1 "stderr lacks"

    case_dir serr_ws 'echo oops >&2'; printf ' \n\t\n' > "$d/s"
    run_rft "$d" --stderr-contains-file "$d/s" --exit 0
    row "--stderr-contains-file: a whitespace-only file fails" 1 "whitespace-only"

    case_dir serr_empty 'echo oops >&2'; : > "$d/s"
    run_rft "$d" --stderr-contains-file "$d/s" --exit 0
    row "--stderr-contains-file: an empty file fails" 1 "whitespace-only"

    # --env-file
    case_dir env_ok 'echo "[$FOO]"'; printf '[bar]\n' > "$d/exp"; printf 'FOO=bar\n' > "$d/e"
    run_rft "$d" --expected "$d/exp" --env-file "$d/e"
    row "--env-file: KEY=VAL reaches the binary" 0 "PASS"

    case_dir env_none 'echo "[$FOO]"'; printf '[bar]\n' > "$d/exp"
    run_rft "$d" --expected "$d/exp"
    row "--env-file: without the file the variable is unset" 1 "output mismatch"

    # reject mode
    reject_dir() {  # name, compile exit, compile stderr
        case_dir "$1" 'echo ran'; : > "$d/t.bin"
        printf '%s\n' "$2" > "$d/t.compile_exit"; printf '%s\n' "$3" > "$d/t.compile_stderr"
        printf 'undefined: x\n' > "$d/e"
    }
    reject_dir rej_ok 1 "t.goo:1:1: error: undefined: x"
    run_rft "$d" --reject --stderr-contains-file "$d/e"
    row "reject: a matching diagnostic passes" 0 "rejected cleanly"

    reject_dir rej_accept 0 "undefined: x"
    run_rft "$d" --reject --stderr-contains-file "$d/e"
    row "reject: a compile that exits 0 fails" 1 "compiled cleanly"

    reject_dir rej_miss 1 "something else"
    run_rft "$d" --reject --stderr-contains-file "$d/e"
    row "reject: a wrong diagnostic fails" 1 "wrong or missing diagnostic"

    reject_dir rej_ws 1 "undefined: x"; printf ' \n' > "$d/e"
    run_rft "$d" --reject --stderr-contains-file "$d/e"
    row "reject: a whitespace-only .err.txt fails" 1 "whitespace-only"

    reject_dir rej_empty 1 "undefined: x"; : > "$d/e"
    run_rft "$d" --reject --stderr-contains-file "$d/e"
    row "reject: an empty .err.txt fails" 1 "whitespace-only"

    # The diagnostic holds the wanted substring AND the marker, so only the
    # marker check can turn this row red.
    reject_dir rej_poison 1 "undefined: x <poisoned>"
    run_rft "$d" --reject --stderr-contains-file "$d/e"
    row "reject: <poisoned> in the diagnostic fails" 1 "marker leaked"

    reject_dir rej_llvm 1 "undefined: x LLVM ERROR"  # also holds the wanted text
    run_rft "$d" --reject --stderr-contains-file "$d/e"
    row "reject: LLVM verifier noise fails" 1 "LLVM verifier"

    reject_dir rej_bin 1 "undefined: x"; echo junk > "$d/t.bin"
    run_rft "$d" --reject --stderr-contains-file "$d/e"
    row "reject: a binary left behind fails" 1 "emitted a binary"

    # Rows for each remaining option and failure path of the run mode. Each
    # one has a mutant of this script that turns it red (task-6f-report.md).
    case_dir def_exit_fail 'echo hi; exit 3'; printf 'hi\n' > "$d/exp"
    run_rft "$d" --expected "$d/exp"
    row "default exit: a status other than 0 fails when no --exit is given" 1 "exit 3, wanted 0"

    case_dir sout_ok 'echo hello world'
    run_rft "$d" --stdout-contains "hello"
    row "--stdout-contains: a present substring passes" 0 "PASS"

    case_dir sout_miss 'echo hello world'
    run_rft "$d" --stdout-contains "absent"
    row "--stdout-contains: a missing substring fails" 1 "stdout lacks"

    case_dir serr_opt_ok 'echo oops >&2'
    run_rft "$d" --stderr-contains "oops"
    row "--stderr-contains: a present substring passes" 0 "PASS"

    case_dir serr_opt_miss 'echo oops >&2'
    run_rft "$d" --stderr-contains "absent"
    row "--stderr-contains: a missing substring fails" 1 "stderr lacks"

    case_dir icase_ok 'echo OOPS >&2'
    run_rft "$d" --stderr-contains "oops" --stderr-ignorecase
    row "--stderr-ignorecase: a different case passes" 0 "PASS"

    case_dir icase_off 'echo OOPS >&2'
    run_rft "$d" --stderr-contains "oops"
    row "--stderr-ignorecase: without it a different case fails" 1 "stderr lacks"

    case_dir compile_fail 'echo ran'; printf '1\n' > "$d/t.compile_exit"
    printf 'ld: undefined reference to x\n' > "$d/t.compile_stderr"
    run_rft "$d" --stdout-contains "ran"
    row "run mode: a compile or link failure fails" 1 "compile/link exit 1"

    reject_dir rej_module 1 "undefined: x Module verification failed"  # also holds the wanted text
    run_rft "$d" --reject --stderr-contains-file "$d/e"
    row "reject: Module verification failed fails" 1 "LLVM verifier"

    # A binary that outlives --timeout: the real timeout path, not a fake exit
    # status of 124 (row "--exit-file: 124" covers only the comparison).
    case_dir hang 'sleep 20'
    run_rft "$d" --stdout-contains "x" --timeout 1
    row "timeout: a binary that outlives --timeout fails" 1 "timeout after 1s"

    # build_fixture.sh creates an EMPTY --bin when the compiler wrote none, so
    # a size test cannot tell that case from a compiler that wrote an empty
    # binary. The build action says which one it was on a second line of the
    # compile-exit file (Make tested -e).
    reject_dir rej_emptybin 1 "undefined: x"; printf '1\nbinary-written\n' > "$d/t.compile_exit"
    run_rft "$d" --reject --stderr-contains-file "$d/e"
    row "reject: an EMPTY binary written by the compiler fails" 1 "emitted a binary"

    # The marker must not disturb a run-mode compile exit.
    case_dir run_marker 'echo hi'; printf '0\nbinary-written\n' > "$d/t.compile_exit"; printf 'hi\n' > "$d/exp"
    run_rft "$d" --expected "$d/exp"
    row "run: the binary-written line does not break the compile exit" 0 "PASS"

    # accept mode: the compile must succeed, and the binary is NOT run. The
    # fake binary exits 3, so a runner that ran it would fail acc_ok.
    accept_dir() {  # name, compile exit, compile stderr
        case_dir "$1" 'exit 3'
        printf '%s\n' "$2" > "$d/t.compile_exit"; printf '%s\n' "$3" > "$d/t.compile_stderr"
    }
    accept_dir acc_ok 0 ""
    run_rft "$d" --accept
    row "accept: a clean compile passes, and the binary is not run" 0 "accepted"

    accept_dir acc_rejected 1 "t.goo:1:1: error: undefined: x"
    run_rft "$d" --accept
    row "accept: a compile that fails fails" 1 "compile/link exit 1"

    accept_dir acc_nobin 0 ""; : > "$d/t.bin"
    run_rft "$d" --accept
    row "accept: a compile that exits 0 and writes no binary fails" 1 "wrote no binary"

    # Stricter than Make: exit 0 does not excuse verifier noise or the marker.
    accept_dir acc_llvm 0 "LLVM ERROR: Broken module found"
    run_rft "$d" --accept
    row "accept: exit 0 with LLVM verifier noise fails" 1 "LLVM verifier"

    accept_dir acc_module 0 "Module verification failed"
    run_rft "$d" --accept
    row "accept: exit 0 with Module verification failed fails" 1 "LLVM verifier"

    accept_dir acc_poison 0 "t.goo:1:1: warning: <poisoned>"
    run_rft "$d" --accept
    row "accept: exit 0 with the <poisoned> marker fails" 1 "marker leaked"

    # A warning is not an error: an accepted compile may print one.
    accept_dir acc_warn 0 "t.goo:1:1: warning: unused variable x"
    run_rft "$d" --accept
    row "accept: a warning on stderr still passes" 0 "accepted"

    accept_dir acc_both 0 ""
    run_rft "$d" --accept --reject --stderr-contains "x"
    row "accept: --accept with --reject is a harness error" 2 "exclusive"

    accept_dir acc_runassert 0 ""
    run_rft "$d" --accept --exit 0
    row "accept: --accept with a run assertion is a harness error" 2 "runs nothing"

    # R61(a): a compiler stopped by a signal exits 128 or more. The diagnostic
    # is on stderr and no binary exists, so only the signal check can fail this.
    reject_dir rej_sig139 139 "t.goo:1:1: error: undefined: x"
    run_rft "$d" --reject --stderr-contains-file "$d/e"
    row "reject: exit 139 with a matching diagnostic fails (signal)" 1 "stopped by a signal: exit 139"

    reject_dir rej_sig128 128 "t.goo:1:1: error: undefined: x"
    run_rft "$d" --reject --stderr-contains-file "$d/e"
    row "reject: exit 128 (the signal boundary) fails" 1 "stopped by a signal: exit 128"

    reject_dir rej_exit127 127 "t.goo:1:1: error: undefined: x"
    run_rft "$d" --reject --stderr-contains-file "$d/e"
    row "reject: exit 127 (below the boundary) passes" 0 "rejected cleanly"

    reject_dir rej_exit1b 1 "t.goo:1:1: error: undefined: x"
    run_rft "$d" --reject --stderr-contains-file "$d/e"
    row "reject: exit 1 with a matching diagnostic still passes" 0 "rejected cleanly"

    # R61(b): --max-error-lines N counts the compile stderr lines that contain
    # the word "error" (grep -c 'error': case sensitive, as the recipes did).
    reject_dir mel_over 1 "t.goo:1:1: error: undefined: x
t.goo:2:1: error: second
t.goo:3:1: error: third"
    run_rft "$d" --reject --stderr-contains-file "$d/e" --max-error-lines 2
    row "--max-error-lines: a count above the maximum fails" 1 "3 error lines, at most 2"

    reject_dir mel_at 1 "t.goo:1:1: error: undefined: x
t.goo:2:1: error: second"
    run_rft "$d" --reject --stderr-contains-file "$d/e" --max-error-lines 2
    row "--max-error-lines: a count at the maximum passes" 0 "rejected cleanly"

    reject_dir mel_case 1 "t.goo:1:1: error: undefined: x
t.goo:2:1: ERROR: shouted
t.goo:3:1: Error: titled"
    run_rft "$d" --reject --stderr-contains-file "$d/e" --max-error-lines 1
    row "--max-error-lines: the match is case sensitive (ERROR and Error do not count)" 0 "rejected cleanly"

    run_rft "$d" --stderr-contains "x" --max-error-lines 1
    row "--max-error-lines without --reject is a harness error" 2 "requires --reject"

    run_rft "$d" --reject --stderr-contains-file "$d/e" --max-error-lines two
    row "--max-error-lines: a malformed value is a harness error" 2 "malformed --max-error-lines"

    # --test-times
    printf -- '--- FAIL: TestX (0.00s)\n    x.goo:3: text\n' > "$W/times.exp"
    for secs in 0.01 12.34; do
        case_dir "times_$secs" "echo '--- FAIL: TestX (${secs}s)'; echo '    x.goo:3: text'"
        run_rft "$d" --expected "$W/times.exp" --test-times
        row "--test-times: a test of $secs s passes" 0 "PASS"
    done

    case_dir times_name "echo '--- FAIL: TestY (0.00s)'; echo '    x.goo:3: text'"
    run_rft "$d" --expected "$W/times.exp" --test-times
    row "--test-times: a wrong test name fails" 1 "output mismatch"

    case_dir times_format "echo '--- FAIL: TestX (0.0s)'; echo '    x.goo:3: text'"
    run_rft "$d" --expected "$W/times.exp" --test-times
    row "--test-times: a wrong format of the time fails" 1 "output mismatch"

    printf -- '--- FAIL: TestX (0.00s)\n    x.goo:3: took (0.00s)\n' > "$W/body.exp"
    case_dir times_body "echo '--- FAIL: TestX (0.00s)'; echo '    x.goo:3: took (0.01s)'"
    run_rft "$d" --expected "$W/body.exp" --test-times
    row "--test-times: a time in another line stays exact" 1 "output mismatch"

    # Without the option, such a fixture is red only on a slow run. So it is an
    # error on each run.
    case_dir times_absent "echo '--- FAIL: TestX (0.00s)'; echo '    x.goo:3: text'"
    run_rft "$d" --expected "$W/times.exp"
    row "a measured time without --test-times is a harness error" 2 "needs --test-times"

    case_dir times_stale 'echo hi'; printf 'hi\n' > "$d/exp"
    run_rft "$d" --expected "$d/exp" --test-times
    row "--test-times: an expected file with no time is a harness error" 2 "has no measured time"

    run_rft "$d" --exit 0 --test-times
    row "--test-times without --expected is a harness error" 2 "requires --expected"

    [ "$bad_self" -ne 0 ] && exit 1
    echo "$SELF: PASS ($rows rows; the control is green and each failure mode turns it red)"
    exit 0
fi

BIN=""; CERR=""; CEXIT=""; EXPECTED=""; WANT_RC=""; STDERR_HAS=""; STDOUT_HAS=""
EXIT_FILE=""; STDERR_FILE=""; ENV_FILE=""
# 30 s is a hang guard, not a verdict: the Make recipes of the family had no
# timeout, so a fixture that runs for seconds under load must not turn red.
MAX_ERRORS=""
TIMEOUT=30; REJECT=0; ACCEPT=0; IGNORECASE=0; RUN_ARGS=""; TEST_TIMES=0

while [ $# -gt 0 ]; do
    case "$1" in
        --bin)             BIN="$2"; shift 2 ;;
        --compile-stderr)  CERR="$2"; shift 2 ;;
        --compile-exit)    CEXIT="$2"; shift 2 ;;
        --expected)        EXPECTED="$2"; shift 2 ;;
        --exit)            WANT_RC="$2"; shift 2 ;;
        --stdout-contains) STDOUT_HAS="$2"; shift 2 ;;
        --stderr-contains) STDERR_HAS="$2"; shift 2 ;;
        --stderr-ignorecase) IGNORECASE=1; shift ;;
        --reject)          REJECT=1; shift ;;
        --accept)          ACCEPT=1; shift ;;
        --max-error-lines) MAX_ERRORS="$2"; shift 2 ;;
        --run-args)        RUN_ARGS="$2"; shift 2 ;;
        --exit-file)       EXIT_FILE="$2"; shift 2 ;;
        --stderr-contains-file) STDERR_FILE="$2"; shift 2 ;;
        --env-file)        ENV_FILE="$2"; shift 2 ;;
        --timeout)         TIMEOUT="$2"; shift 2 ;;
        --test-times)      TEST_TIMES=1; shift ;;
        *) echo "run_fixture_test: unknown argument '$1'"; exit 2 ;;
    esac
done

for req in BIN CERR CEXIT; do
    if [ -z "${!req}" ]; then echo "run_fixture_test: --${req,,} is required"; exit 2; fi
done
[ -e "$BIN" ]   || { echo "run_fixture_test: '$BIN' does not exist"; exit 2; }
[ -r "$CERR" ]  || { echo "run_fixture_test: '$CERR' is not readable"; exit 2; }
[ -r "$CEXIT" ] || { echo "run_fixture_test: '$CEXIT' is not readable"; exit 2; }
# Line 1 is the compiler exit status. A line "binary-written" follows when the
# compiler itself wrote the binary (tools/build_fixture.sh).
cexit="$(head -n 1 "$CEXIT")"
BIN_WRITTEN=0; grep -qx 'binary-written' "$CEXIT" && BIN_WRITTEN=1
case "$cexit" in ''|*[!0-9]*) echo "run_fixture_test: malformed compile exit '$cexit'"; exit 2 ;; esac

if [ -n "$EXIT_FILE" ] && [ -n "$WANT_RC" ]; then
    echo "run_fixture_test: --exit and --exit-file are exclusive"; exit 2
fi
if [ -n "$STDERR_FILE" ] && [ -n "$STDERR_HAS" ]; then
    echo "run_fixture_test: --stderr-contains and --stderr-contains-file are exclusive"; exit 2
fi
for f in "$EXIT_FILE" "$STDERR_FILE" "$ENV_FILE"; do
    if [ -n "$f" ] && [ ! -r "$f" ]; then echo "run_fixture_test: sidecar '$f' is not readable"; exit 2; fi
done
if [ "$REJECT" -eq 1 ] && [ -z "$STDERR_HAS" ] && [ -z "$STDERR_FILE" ]; then
    echo "run_fixture_test: --reject requires --stderr-contains or --stderr-contains-file"; exit 2
fi
if [ -n "$MAX_ERRORS" ]; then
    case "$MAX_ERRORS" in ''|*[!0-9]*) echo "run_fixture_test: malformed --max-error-lines '$MAX_ERRORS'"; exit 2 ;; esac
    if [ "$REJECT" -ne 1 ]; then echo "run_fixture_test: --max-error-lines requires --reject"; exit 2; fi
fi
if [ "$ACCEPT" -eq 1 ] && [ "$REJECT" -eq 1 ]; then
    echo "run_fixture_test: --accept and --reject are exclusive"; exit 2
fi
# An accept test runs nothing, so a run assertion next to it would be silently
# ignored. Refuse it instead.
if [ "$ACCEPT" -eq 1 ] && [ -n "$EXPECTED$WANT_RC$EXIT_FILE$STDERR_HAS$STDERR_FILE$STDOUT_HAS$ENV_FILE$RUN_ARGS" ]; then
    echo "run_fixture_test: --accept runs nothing, so it takes no run assertion"; exit 2
fi
if [ "$REJECT" -eq 0 ] && [ "$ACCEPT" -eq 0 ] && [ -z "$EXPECTED" ] && [ -z "$WANT_RC" ] && [ -z "$EXIT_FILE" ] && [ -z "$STDERR_HAS" ] && [ -z "$STDERR_FILE" ] && [ -z "$STDOUT_HAS" ]; then
    echo "run_fixture_test: no assertion given"; exit 2
fi
if [ -n "$EXPECTED" ] && [ ! -r "$EXPECTED" ]; then
    echo "run_fixture_test: expected file '$EXPECTED' is missing"; exit 2
fi
TIME_LINE='^(--- FAIL: [^ ]+) \([0-9]+\.[0-9]{2}s\)$'
has_time=0
if [ -n "$EXPECTED" ] && grep -qE -- "$TIME_LINE" "$EXPECTED"; then has_time=1; fi
if [ "$TEST_TIMES" -eq 1 ]; then
    if [ -z "$EXPECTED" ]; then echo "run_fixture_test: --test-times requires --expected"; exit 2; fi
    if [ "$has_time" -eq 0 ]; then
        echo "run_fixture_test: --test-times, but '$EXPECTED' has no measured time"; exit 2
    fi
elif [ "$has_time" -eq 1 ]; then
    echo "run_fixture_test: '$EXPECTED' has the measured time of a test, so it needs --test-times (test_times in tools/goo_fixture.bzl)"
    exit 2
fi
if [ -n "$WANT_RC" ]; then
    case "$WANT_RC" in ''|*[!0-9]*) echo "run_fixture_test: malformed --exit '$WANT_RC'"; exit 2 ;; esac
fi
for s in "$STDERR_HAS" "$STDOUT_HAS"; do
    if [ -n "$s" ] && ! grep -q '[^[:space:]]' <<<"$s"; then
        echo "run_fixture_test: a whitespace-only substring matches anything"; exit 2
    fi
done

name="$(basename "$BIN" .bin)"

# A sidecar substring that is empty or whitespace-only would match any stderr
# (grep -qF with an empty pattern). It is a verdict about the fixture, so it
# fails the test rather than the harness.
if [ -n "$STDERR_FILE" ]; then
    if ! grep -q '[^[:space:]]' "$STDERR_FILE"; then
        echo "run_fixture_test: FAIL $name (empty/whitespace-only sidecar $STDERR_FILE would match any stderr)"; exit 1
    fi
    STDERR_HAS="$(cat "$STDERR_FILE")"
fi

stderr_match() {
    if [ "$IGNORECASE" -eq 1 ]; then
        grep -qiF -- "$STDERR_HAS" "$1"
    else
        grep -qF -- "$STDERR_HAS" "$1"
    fi
}

if [ "$REJECT" -eq 1 ]; then
    if [ "$cexit" -eq 0 ]; then
        echo "run_fixture_test: FAIL $name (compiled cleanly; it must be rejected)"; exit 1
    fi
    # The compiler installs no signal handler, so a crash is an exit of 128 or
    # more. Without this check, a compiler that prints the diagnostic and then
    # crashes passes (R61a).
    if [ "$cexit" -ge 128 ]; then
        echo "run_fixture_test: FAIL $name (compiler stopped by a signal: exit $cexit)"
        head -20 "$CERR"; exit 1
    fi
    if [ "$BIN_WRITTEN" -eq 1 ] || [ -s "$BIN" ]; then
        echo "run_fixture_test: FAIL $name (emitted a binary despite the error)"; exit 1
    fi
    if grep -qiE "Module verification failed|LLVM ERROR" "$CERR"; then
        echo "run_fixture_test: FAIL $name (invalid IR reached the LLVM verifier instead of a clean rejection)"
        head -20 "$CERR"; exit 1
    fi
    # TYPE_POISON's internal marker must never reach a diagnostic
    # (run_golden_reject.sh, P2.8 fix F1).
    if grep -qF -- '<poisoned>' "$CERR"; then
        echo "run_fixture_test: FAIL $name (internal <poisoned> marker leaked into the diagnostic)"
        head -10 "$CERR"; exit 1
    fi
    if ! stderr_match "$CERR"; then
        echo "run_fixture_test: FAIL $name (wrong or missing diagnostic; wanted '$STDERR_HAS')"
        head -20 "$CERR"; exit 1
    fi
    # R61b: the cascade gates bound the error lines (grep -c 'error' in the
    # recipes: case sensitive, a count of lines).
    if [ -n "$MAX_ERRORS" ]; then
        errcount="$(grep -c 'error' "$CERR")"
        if [ "$errcount" -gt "$MAX_ERRORS" ]; then
            echo "run_fixture_test: FAIL $name (cascade: $errcount error lines, at most $MAX_ERRORS)"
            head -20 "$CERR"; exit 1
        fi
    fi
    echo "run_fixture_test: PASS $name (rejected cleanly)"
    exit 0
fi

if [ "$ACCEPT" -eq 1 ]; then
    if [ "$cexit" -ne 0 ]; then
        echo "run_fixture_test: FAIL $name (compile/link exit $cexit; it must be accepted)"
        head -20 "$CERR"; exit 1
    fi
    if [ ! -s "$BIN" ]; then
        echo "run_fixture_test: FAIL $name (the compile exited 0 and wrote no binary)"; exit 1
    fi
    # Stricter than the Make recipes, which tested only the exit status (owner,
    # 2026-12-03): a compile that exits 0 while the verifier complains, or that
    # leaks TYPE_POISON's marker, is a compiler bug that exit 0 would hide.
    if grep -qiE "Module verification failed|LLVM ERROR" "$CERR"; then
        echo "run_fixture_test: FAIL $name (exit 0, but the LLVM verifier complained)"
        head -20 "$CERR"; exit 1
    fi
    if grep -qF -- '<poisoned>' "$CERR"; then
        echo "run_fixture_test: FAIL $name (exit 0, but the internal <poisoned> marker leaked)"
        head -10 "$CERR"; exit 1
    fi
    echo "run_fixture_test: PASS $name (accepted)"
    exit 0
fi

if [ "$cexit" -ne 0 ]; then
    echo "run_fixture_test: FAIL $name (compile/link exit $cexit)"
    head -20 "$CERR"; exit 1
fi
if [ ! -s "$BIN" ]; then
    echo "run_fixture_test: FAIL $name (the compile exited 0 and wrote no binary)"; exit 1
fi

work="${TEST_TMPDIR:-$(mktemp -d)}"
mkdir -p "$work"
# Copy to a path that is not a symlink into the output tree, so the file is
# executable whatever the runfiles layout is.
if ! cp "$BIN" "$work/$name.run" || ! chmod +x "$work/$name.run"; then
    echo "run_fixture_test: cannot stage the binary"; exit 2
fi

# shellcheck disable=SC2086  # RUN_ARGS is a word list on purpose
if [ -n "$ENV_FILE" ]; then
    # Sourced in a subshell, as run_golden.sh does, so the variables reach the
    # binary and not this script.
    (set -a; . "$ENV_FILE"; set +a; exec timeout -k 5 "$TIMEOUT" "$work/$name.run" $RUN_ARGS) >"$work/stdout" 2>"$work/stderr"
else
    timeout -k 5 "$TIMEOUT" "$work/$name.run" $RUN_ARGS >"$work/stdout" 2>"$work/stderr"
fi
rc=$?

# The stderr of the program has the cause: a panic, or the report of a sanitizer.
fail_run() {
    echo "run_fixture_test: FAIL $name ($1)"
    if [ -s "$work/stderr" ]; then
        echo "--- the first lines of its stderr"; head -40 "$work/stderr"
    fi
    exit 1
}

if [ "$rc" -eq 124 ]; then fail_run "timeout after ${TIMEOUT}s"; fi

if [ -n "$EXPECTED" ]; then
    printed="$work/stdout"
    if [ "$TEST_TIMES" -eq 1 ]; then
        printed="$work/stdout.times"
        if ! sed -E "s/$TIME_LINE/\\1 (0.00s)/" "$work/stdout" > "$printed"; then
            echo "run_fixture_test: cannot rewrite the measured times"; exit 2
        fi
    fi
    if ! diff -u "$EXPECTED" "$printed" > "$work/diff"; then
        head -20 "$work/diff"
        fail_run "output mismatch"
    fi
fi
want="${WANT_RC:-0}"
if [ -n "$EXIT_FILE" ]; then
    want="$(tr -d '[:space:]' < "$EXIT_FILE")"
    case "$want" in
        ''|*[!0-9]*) echo "run_fixture_test: FAIL $name (malformed exit sidecar $EXIT_FILE: '$want')"; exit 1 ;;
    esac
fi
if [ "$rc" -ne "$want" ]; then
    fail_run "exit $rc, wanted $want"
fi
if [ -n "$STDOUT_HAS" ] && ! grep -qF -- "$STDOUT_HAS" "$work/stdout"; then
    fail_run "stdout lacks '$STDOUT_HAS'"
fi
if [ -n "$STDERR_HAS" ] && ! stderr_match "$work/stderr"; then
    fail_run "stderr lacks '$STDERR_HAS'"
fi
echo "run_fixture_test: PASS $name"
exit 0
