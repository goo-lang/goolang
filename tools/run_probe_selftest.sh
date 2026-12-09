#!/usr/bin/env bash
# Self-test of tools/run_probe.sh, the shared runner of the probe macros.
#
# Usage: run_probe_selftest.sh [path/to/run_probe.sh]
#
# The runner is driven with a STUB compiler: a shell script that prints fixed
# stdout and stderr and exits with a fixed code. No real compile happens, so
# every verdict below is a verdict about the runner and nothing else. Each
# assertion flag has a case that must pass and a case that must fail, and the
# misuse cases must exit 2 (the harness refuses them, it does not judge them).
#
# The suite proves that it can go red: the last step feeds the case runner a
# case with a deliberately WRONG expected verdict and requires the failure
# counter to move. A harness that cannot report a mismatch passes everything.
#
# Exit: 0 every case matched, 1 a case did not match, 2 the harness is broken.
set -uo pipefail

RUNNER="${1:-tools/run_probe.sh}"
[ -r "$RUNNER" ] || { echo "run_probe_selftest: runner '$RUNNER' is not readable"; exit 2; }

W="$(mktemp -d "${TEST_TMPDIR:-/tmp}/rps.XXXXXX")" || { echo "run_probe_selftest: no scratch directory"; exit 2; }
trap 'rm -rf "$W"' EXIT

# The stub compiler. STUB_CRC is the compile exit code, STUB_CERR the compile
# stderr, STUB_EMIT_BIN=1 makes a failed compile leave a binary behind,
# STUB_OUT / STUB_ERR / STUB_RC are what the compiled program prints and
# returns. STUB_SLEEP=N makes the compile sleep N seconds first, to stand in
# for a hung compiler. printf %b turns \n in a value into a newline.
cat > "$W/goo" <<'STUB'
#!/usr/bin/env bash
out=""
while [ $# -gt 0 ]; do [ "$1" = "-o" ] && out="$2"; shift; done
write_bin() {
    {
        echo '#!/usr/bin/env bash'
        [ "${STUB_RUN_IGNORE_TERM:-0}" = 1 ] && echo "trap '' TERM"
        [ -n "${STUB_RUN_SLEEP:-}" ] && echo "sleep $STUB_RUN_SLEEP"
        echo "printf '%b' \"\$STUB_OUT\""
        echo "printf '%b' \"\$STUB_ERR\" >&2"
        echo 'exit "${STUB_RC:-0}"'
    } > "$out"
    chmod +x "$out"
}
# STUB_IGNORE_TERM=1 ignores SIGTERM (a ignored signal is inherited by sleep),
# so only the KILL that `timeout -k` sends can stop it.
[ "${STUB_IGNORE_TERM:-0}" = 1 ] && trap '' TERM
[ -n "${STUB_SLEEP:-}" ] && sleep "$STUB_SLEEP"
[ -n "${STUB_CERR:-}" ] && printf '%b' "$STUB_CERR" >&2
if [ "${STUB_CRC:-0}" -ne 0 ]; then
    [ "${STUB_EMIT_BIN:-0}" = 1 ] && write_bin
    exit "$STUB_CRC"
fi
write_bin
exit 0
STUB
chmod +x "$W/goo"
: > "$W/libstub.a"
printf 'package main\n' > "$W/p.goo"
# A compiler that is executable but cannot start: `timeout` reports 127.
printf '#!/nonexistent/interpreter\n' > "$W/badgoo"
chmod +x "$W/badgoo"

FAILS=0
CASES=0

# case NAME WANT_RC [VAR=value ...] -- RUNNER_ARGS...
run_case() {
    local name="$1" want="$2"; shift 2
    local -a envs=()
    while [ $# -gt 0 ] && [ "$1" != "--" ]; do envs+=("$1"); shift; done
    [ "${1:-}" = "--" ] && shift
    local got
    CASES=$((CASES + 1))
    (
        unset STUB_SLEEP STUB_IGNORE_TERM STUB_RUN_SLEEP STUB_RUN_IGNORE_TERM RUN_PROBE_KILL_AFTER STUB_CRC STUB_CERR STUB_EMIT_BIN STUB_OUT STUB_ERR STUB_RC
        for kv in "${envs[@]}"; do export "$kv"; done
        bash "$RUNNER" --compiler "$W/goo" --archive "$W/libstub.a" --src "$W/p.goo" "$@" \
            >"$W/case.log" 2>&1
    )
    got=$?
    if [ "$got" -eq "$want" ]; then
        echo "    ok:   $name (exit $got)"
    else
        echo "    FAIL: $name (exit $got, want $want)"
        sed 's/^/          /' "$W/case.log" | head -8
        FAILS=$((FAILS + 1))
    fi
}

# msg_case NAME WANT_RC MESSAGE [VAR=value ...] -- RUNNER_ARGS...
# An exit code alone cannot tell one refusal from another: an unknown flag and
# a misuse both exit 2, and two different failures both exit 1. msg_case also
# requires the runner to print MESSAGE, so the case proves WHICH rule fired.
msg_case() {
    local name="$1" want="$2" msg="$3"; shift 3
    local before=$FAILS
    run_case "$name" "$want" "$@"
    [ "$FAILS" -ne "$before" ] && return
    if ! grep -qF -- "$msg" "$W/case.log"; then
        echo "    FAIL: $name (exit $want, but no '$msg' in the output)"
        sed 's/^/          /' "$W/case.log" | head -8
        FAILS=$((FAILS + 1))
    fi
}

echo "--- --stdout-equals"
run_case "stdout-equals: exact line passes"        0 STUB_OUT='7\n' -- --stdout-equals 7
run_case "stdout-equals: other value fails"        1 STUB_OUT='8\n' -- --stdout-equals 7
run_case "stdout-equals: trailing space fails"     1 STUB_OUT='7 7 \n' -- --stdout-equals '7 7'
run_case "stdout-equals: trailing space exact passes" 0 STUB_OUT='7 7 \n' -- --stdout-equals '7 7 '
run_case "stdout-equals: missing final newline fails" 1 STUB_OUT='7' -- --stdout-equals 7
run_case "stdout-equals: extra newline fails"      1 STUB_OUT='7\n\n' -- --stdout-equals 7
run_case "stdout-equals: multi-line passes"        0 STUB_OUT='7\n7\n' -- --stdout-equals $'7\n7'
run_case "stdout-equals: CR byte is kept"          1 STUB_OUT='7\r\n' -- --stdout-equals 7
run_case "stdout-equals: empty value is misuse"    2 STUB_OUT='\n' -- --stdout-equals ''
run_case "stdout-equals: blank value is misuse"    2 STUB_OUT='\n' -- --stdout-equals '  '

echo "--- --stderr-regex"
run_case "stderr-regex: alternation matches"       0 STUB_ERR='cannot print x\n' -- --stderr-regex 'unsupported|cannot print'
run_case "stderr-regex: no match fails"            1 STUB_ERR='all fine\n' -- --stderr-regex 'unsupported|cannot print'
run_case "stderr-regex: case differs fails"        1 STUB_ERR='CANNOT PRINT\n' -- --stderr-regex 'cannot print'
run_case "stderr-regex: ignorecase passes"         0 STUB_ERR='CANNOT PRINT\n' -- --stderr-regex 'cannot print' --stderr-ignorecase
run_case "stderr-regex: second pattern must match" 1 STUB_ERR='aaa\n' -- --stderr-regex aaa --stderr-regex bbb
run_case "stderr-regex: bad ERE is misuse"         2 STUB_ERR='x\n' -- --stderr-regex '('
run_case "stderr-regex: blank pattern is misuse"   2 STUB_ERR='x\n' -- --stderr-regex ' '
run_case "stderr-regex: empty pattern is misuse"   2 STUB_ERR='x\n' -- --stderr-regex ''
run_case "stderr-regex: empty alternative is misuse" 2 STUB_ERR='oops\n' -- --stderr-regex 'zzz|'
run_case "stderr-regex: optional-only is misuse"  2 STUB_ERR='oops\n' -- --stderr-regex 'z*'
run_case "stderr-regex: newline in value is misuse" 2 STUB_ERR='oops\n' -- --stderr-regex $'zzz\noops'
run_case "stderr-contains: newline in value is misuse" 2 STUB_ERR='oops\n' -- --stderr-contains $'zzz\noops'
run_case "stderr-excludes: newline in value is misuse" 2 STUB_ERR='oops\n' -- --stderr-contains oops --stderr-excludes $'zzz\nyyy'
# An old reject target (a diagnostic, no --reject-only) keeps its verdict on a
# compiler crash: the signal rule applies to --reject-only only (D1 review).
run_case "reject (old): crash with diagnostic keeps its pass" 0 STUB_CRC=139 STUB_CERR='error: a bad thing\n' -- --reject --stderr-contains 'bad thing'
run_case "stderr-regex: reject mode passes"        0 STUB_CRC=1 STUB_CERR='error: a bad thing\n' -- --reject --stderr-regex 'bad (thing|idea)'
run_case "stderr-regex: reject mode fails"         1 STUB_CRC=1 STUB_CERR='error: other\n' -- --reject --stderr-regex 'bad (thing|idea)'

echo "--- --stderr-contains (repeatable)"
run_case "stderr-contains: one value passes"       0 STUB_ERR='alpha beta\n' -- --stderr-contains alpha
run_case "stderr-contains: one value fails"        1 STUB_ERR='alpha beta\n' -- --stderr-contains gamma
run_case "stderr-contains: both values pass"       0 STUB_ERR='alpha beta\n' -- --stderr-contains alpha --stderr-contains beta
run_case "stderr-contains: second missing fails"   1 STUB_ERR='alpha\n' -- --stderr-contains alpha --stderr-contains beta
run_case "stderr-contains: first missing fails"    1 STUB_ERR='beta\n' -- --stderr-contains alpha --stderr-contains beta
run_case "stderr-contains: blank value is misuse"  2 STUB_ERR='alpha\n' -- --stderr-contains '  '
run_case "stderr-contains: blank 2nd is misuse"    2 STUB_ERR='alpha\n' -- --stderr-contains alpha --stderr-contains ' '
run_case "stderr-contains: reject needs both"      1 STUB_CRC=1 STUB_CERR='error one\n' -- --reject --stderr-contains one --stderr-contains two
run_case "stderr-contains: reject both pass"       0 STUB_CRC=1 STUB_CERR='error one two\n' -- --reject --stderr-contains one --stderr-contains two

echo "--- --stderr-excludes"
run_case "stderr-excludes: absent passes"          0 STUB_ERR='fine\n' -- --stderr-excludes boom
run_case "stderr-excludes: present fails"          1 STUB_ERR='a boom b\n' -- --stderr-excludes boom
run_case "stderr-excludes: 2nd present fails"      1 STUB_ERR='a bang b\n' -- --stderr-excludes boom --stderr-excludes bang
run_case "stderr-excludes: other case passes"      0 STUB_ERR='BOOM\n' -- --stderr-excludes boom
run_case "stderr-excludes: ignorecase fails"       1 STUB_ERR='BOOM\n' -- --stderr-excludes boom --stderr-ignorecase
run_case "stderr-excludes: fixed string, no regex" 0 STUB_ERR='abc\n' -- --stderr-excludes 'a.c'
run_case "stderr-excludes: blank value is misuse"  2 STUB_ERR='x\n' -- --stderr-excludes ' '
run_case "stderr-excludes: reject mode fails"      1 STUB_CRC=1 STUB_CERR='error Undefined variable\n' -- --reject --stderr-contains error --stderr-excludes 'Undefined variable'
run_case "stderr-excludes: reject mode passes"     0 STUB_CRC=1 STUB_CERR='error cannot convert\n' -- --reject --stderr-contains error --stderr-excludes 'Undefined variable'

echo "--- --compile-stderr-excludes"
# The flag reads the COMPILE stderr. The stream is the point of every case
# here: STUB_CERR is what the compiler prints, STUB_ERR is what the program
# prints when it runs.
run_case "compile-excludes: value on compile stderr fails" 1 STUB_CERR='warning: syntax error recovered\n' -- --exit 0 --compile-stderr-excludes 'syntax error'
run_case "compile-excludes: value only on run stderr passes" 0 STUB_ERR='syntax error\n' -- --exit 0 --compile-stderr-excludes 'syntax error'
run_case "compile-excludes: clean compile passes"  0 STUB_CERR='note: fine\n' -- --exit 0 --compile-stderr-excludes 'syntax error'
run_case "compile-excludes: 2nd value present fails" 1 STUB_CERR='LLVM ERROR\n' -- --exit 0 --compile-stderr-excludes 'syntax error' --compile-stderr-excludes 'LLVM ERROR'
run_case "compile-excludes: other case passes"     0 STUB_CERR='SYNTAX ERROR\n' -- --exit 0 --compile-stderr-excludes 'syntax error'
run_case "compile-excludes: ignorecase other case fails" 1 STUB_CERR='SYNTAX ERROR\n' -- --exit 0 --compile-stderr-excludes 'syntax error' --stderr-ignorecase
run_case "compile-excludes: ignorecase clean passes" 0 STUB_CERR='note\n' -- --exit 0 --compile-stderr-excludes 'syntax error' --stderr-ignorecase
run_case "compile-excludes: fixed string, no regex" 0 STUB_CERR='abc\n' -- --exit 0 --compile-stderr-excludes 'a.c'
run_case "compile-excludes: failed compile still fails" 1 STUB_CRC=1 STUB_CERR='error\n' -- --exit 0 --compile-stderr-excludes 'syntax error'
run_case "compile-excludes: does not filter run stderr" 1 STUB_ERR='boom\n' -- --exit 0 --compile-stderr-excludes 'syntax error' --stderr-contains 'absent'
run_case "compile-excludes: beside a run check passes" 0 STUB_OUT='7\n' -- --stdout-equals 7 --compile-stderr-excludes 'syntax error'
msg_case "compile-excludes alone is misuse"        2 'no assertion given' -- --compile-stderr-excludes 'syntax error'
msg_case "compile-excludes: blank value is misuse" 2 'matches anything' -- --exit 0 --compile-stderr-excludes '  '
msg_case "compile-excludes: empty value is misuse" 2 'matches anything' -- --exit 0 --compile-stderr-excludes ''
msg_case "compile-excludes: newline value is misuse" 2 'must be one line' STUB_CERR='yyy\n' -- --exit 0 --compile-stderr-excludes $'zzz\nyyy'
msg_case "compile-excludes: no value is misuse"    2 '--compile-stderr-excludes needs a value' -- --exit 0 --compile-stderr-excludes
msg_case "compile-excludes with --reject is misuse" 2 'cannot combine with --reject' STUB_CRC=1 STUB_CERR='error x\n' -- --reject --stderr-contains error --compile-stderr-excludes 'syntax error'
msg_case "compile-excludes with --stdout-not is misuse" 2 'cannot combine with --stdout-not' STUB_OUT='6\n' -- --stdout-not 5 --compile-stderr-excludes 'syntax error'
printf '7\n' > "$W/exp7.txt"
F='compile stderr holds forbidden'
msg_case "compile-excludes: --expected mode fails"      1 "$F" STUB_OUT='7\n' STUB_CERR='syntax error\n' -- --expected "$W/exp7.txt" --compile-stderr-excludes 'syntax error'
msg_case "compile-excludes: --exit-nonzero mode fails"  1 "$F" STUB_RC=3 STUB_CERR='syntax error\n' -- --exit-nonzero --compile-stderr-excludes 'syntax error'
msg_case "compile-excludes: --stdout-contains mode fails" 1 "$F" STUB_OUT='abc\n' STUB_CERR='syntax error\n' -- --stdout-contains abc --compile-stderr-excludes 'syntax error'
msg_case "compile-excludes: value starting with - fails" 1 "$F" STUB_CERR='-x bad\n' -- --exit 0 --compile-stderr-excludes '-x bad'
run_case "compile-excludes: --expected mode, clean, passes" 0 STUB_OUT='7\n' -- --expected "$W/exp7.txt" --compile-stderr-excludes 'syntax error'

echo "--- --exit-nonzero"
run_case "exit-nonzero: exit 3 passes"             0 STUB_RC=3 -- --exit-nonzero
run_case "exit-nonzero: exit 127 passes"           0 STUB_RC=127 -- --exit-nonzero
run_case "exit-nonzero: exit 0 fails"              1 STUB_RC=0 -- --exit-nonzero
run_case "exit-nonzero: exit 124 fails"            1 STUB_RC=124 -- --exit-nonzero
run_case "exit-nonzero: exit 128 fails (R61a)"     1 STUB_RC=128 -- --exit-nonzero
run_case "exit-nonzero: exit 139 fails (R61a)"     1 STUB_RC=139 -- --exit-nonzero
run_case "exit-nonzero: compile failure fails"     1 STUB_CRC=1 -- --exit-nonzero
run_case "exit-nonzero: with message passes"       0 STUB_RC=2 STUB_ERR='bounds check failed\n' -- --exit-nonzero --stderr-contains 'bounds check'
run_case "exit-nonzero with --exit is misuse"      2 STUB_RC=3 -- --exit-nonzero --exit 3
run_case "exit-nonzero with --reject is misuse"    2 STUB_CRC=1 STUB_CERR='error x\n' -- --reject --stderr-contains error --exit-nonzero

echo "--- --stdout-not"
run_case "stdout-not: compile failure passes"      0 STUB_CRC=1 STUB_CERR='syntax error\n' -- --stdout-not 5
run_case "stdout-not: other output passes"         0 STUB_OUT='6\n' -- --stdout-not 5
run_case "stdout-not: equal output fails"          1 STUB_OUT='5\n' -- --stdout-not 5
run_case "stdout-not: equal after newline strip"   1 STUB_OUT='5\n\n' -- --stdout-not 5
run_case "stdout-not: verifier noise on reject"    1 STUB_CRC=1 STUB_CERR='Module verification failed\n' -- --stdout-not 5
run_case "stdout-not: LLVM ERROR on reject"        1 STUB_CRC=1 STUB_CERR='fatal LLVM ERROR: x\n' -- --stdout-not 5
run_case "stdout-not: noise on a good compile"     1 STUB_CERR='LLVM ERROR\n' STUB_OUT='6\n' -- --stdout-not 5
run_case "stdout-not: run crash fails"             1 STUB_OUT='6\n' STUB_RC=139 -- --stdout-not 5
run_case "stdout-not: blank value is misuse"       2 STUB_OUT='6\n' -- --stdout-not ' '
run_case "stdout-not with --exit is misuse"        2 STUB_OUT='6\n' -- --stdout-not 5 --exit 0
run_case "stdout-not with --reject is misuse"      2 STUB_CRC=1 STUB_CERR='error\n' -- --reject --stderr-contains error --stdout-not 5

echo "--- --reject-only"
run_case "reject-only: clean reject passes"        0 STUB_CRC=1 STUB_CERR='error: nope\n' -- --reject --reject-only --reason 'the recipe names no text'
run_case "reject-only: clean compile fails"        1 -- --reject --reject-only --reason 'r'
run_case "reject-only: binary left behind fails"   1 STUB_CRC=1 STUB_EMIT_BIN=1 STUB_CERR='error\n' -- --reject --reject-only --reason 'r'
run_case "reject-only: verifier noise fails"       1 STUB_CRC=1 STUB_CERR='Module verification failed\n' -- --reject --reject-only --reason 'r'
run_case "reject-only: no reason is misuse"        2 STUB_CRC=1 STUB_CERR='error\n' -- --reject --reject-only
run_case "reject-only: blank reason is misuse"     2 STUB_CRC=1 STUB_CERR='error\n' -- --reject --reject-only --reason ' '
run_case "reject-only: crash exit 139 fails"       1 STUB_CRC=139 STUB_CERR='error\n' -- --reject --reject-only --reason 'r'
run_case "reject without a diagnostic is misuse"   2 STUB_CRC=1 STUB_CERR='error\n' -- --reject
run_case "reject-only with a diagnostic is misuse" 2 STUB_CRC=1 STUB_CERR='error x\n' -- --reject --reject-only --reason r --stderr-contains x
run_case "reject-only without --reject is misuse"  2 -- --reject-only --reason r --stdout-contains x
run_case "reason without --reject-only is misuse"  2 STUB_CRC=1 STUB_CERR='error x\n' -- --reject --stderr-contains x --reason r

echo "--- unchanged behaviour"
run_case "no assertion is misuse"                  2 -- --timeout 5
run_case "only an excludes is an assertion"        0 STUB_ERR='ok\n' -- --stderr-excludes boom
run_case "exit N still compares"                   0 STUB_RC=3 -- --exit 3
run_case "exit N mismatch fails"                   1 STUB_RC=4 -- --exit 3
run_case "run timeout exit 124 fails"              1 STUB_RC=124 -- --exit 124
run_case "stdout-contains passes"                  0 STUB_OUT='hello world\n' -- --stdout-contains world
run_case "stdout-contains fails"                   1 STUB_OUT='hello\n' -- --stdout-contains world
run_case "unknown flag is misuse"                  2 -- --no-such-flag

echo "--- --compile-timeout"
# A hang must be a FAIL in every mode. The run-mode, --reject and --stdout-not
# cases below each sleep 3 s against a 1 s limit.
msg_case "compile-timeout: hang fails in run mode"  1 'compiler hung' STUB_SLEEP=3 -- --exit 0 --compile-timeout 1
msg_case "compile-timeout: message names the limit" 1 'after 1s' STUB_SLEEP=3 -- --exit 0 --compile-timeout 1
# Without the fix a hang compiled cleanly and counted as a rejection (exit 124
# is below 128). It must never be a rejection.
msg_case "compile-timeout: hang is not a rejection" 1 'compiler hung' STUB_SLEEP=3 STUB_CRC=1 STUB_CERR='syntax error\n' -- --reject --stderr-contains 'syntax error' --compile-timeout 1
msg_case "compile-timeout: hang is not a reject-only" 1 'compiler hung' STUB_SLEEP=3 STUB_CRC=1 -- --reject --reject-only --reason 'no diagnostic' --compile-timeout 1
# --stdout-not passes on a failed compile, so a hang must not hide there.
msg_case "compile-timeout: hang fails stdout-not"   1 'compiler hung' STUB_SLEEP=3 STUB_CRC=1 -- --stdout-not 7 --compile-timeout 1
run_case "compile-timeout: fast compile passes"     0 STUB_OUT='7\n' -- --exit 0 --compile-timeout 1
run_case "compile-timeout: fast reject passes"      0 STUB_CRC=1 STUB_CERR='syntax error\n' -- --reject --stderr-contains 'syntax error' --compile-timeout 1
run_case "compile-timeout: fast stdout-not passes"  0 STUB_OUT='8\n' -- --stdout-not 7 --compile-timeout 1
# The default limit must not fire on a quick compile.
run_case "compile-timeout: default passes a fast compile" 0 STUB_OUT='7\n' -- --exit 0
# A compiler that exits 124 on its own cannot be told from a timeout: the
# runner sees only the exit code. It reports "compiler hung" rather than
# trusting 124 as a rejection, the same rule the run side applies to rc 124.
msg_case "compile-timeout: own exit 124 is a hang"  1 'compiler hung' STUB_CRC=124 STUB_CERR='syntax error\n' -- --reject --stderr-contains 'syntax error'
msg_case "compile-timeout: own exit 124 fails stdout-not" 1 'compiler hung' STUB_CRC=124 -- --stdout-not 7
msg_case "compile-timeout: 0 is misuse"       2 'positive integer' -- --exit 0 --compile-timeout 0
msg_case "compile-timeout: -1 is misuse"      2 'positive integer' -- --exit 0 --compile-timeout -1
msg_case "compile-timeout: abc is misuse"     2 'positive integer' -- --exit 0 --compile-timeout abc
msg_case "compile-timeout: 1.5 is misuse"     2 'positive integer' -- --exit 0 --compile-timeout 1.5
msg_case "compile-timeout: empty is misuse"   2 'positive integer' -- --exit 0 --compile-timeout ''
msg_case "compile-timeout: missing value is misuse" 2 'needs a value' -- --exit 0 --compile-timeout

echo "--- --compile-timeout: a process that ignores SIGTERM"
# `timeout` without -k waits for the child to die. A stub that ignores TERM
# and sleeps 30 s must be stopped by the KILL after limit + RUN_PROBE_KILL_AFTER
# (set to 1 here so the case takes about 2 s, not 6 s). `timeout` then exits
# 137, which the runner must still report as a hang, not as a plain signal.
t0=$SECONDS
msg_case "kill-after: compile ignoring TERM is a hang"  1 'compiler hung' STUB_SLEEP=30 STUB_IGNORE_TERM=1 RUN_PROBE_KILL_AFTER=1 -- --exit 0 --compile-timeout 1
msg_case "kill-after: hang ignoring TERM fails reject"  1 'compiler hung' STUB_SLEEP=30 STUB_IGNORE_TERM=1 STUB_CRC=1 RUN_PROBE_KILL_AFTER=1 -- --reject --stderr-contains x --compile-timeout 1
msg_case "kill-after: run ignoring TERM is a timeout"   1 'timeout after 1s' STUB_RUN_SLEEP=30 STUB_RUN_IGNORE_TERM=1 RUN_PROBE_KILL_AFTER=1 -- --exit 0 --timeout 1
msg_case "kill-after: stdout-not run ignoring TERM"     1 'timeout after 1s' STUB_RUN_SLEEP=30 STUB_RUN_IGNORE_TERM=1 RUN_PROBE_KILL_AFTER=1 -- --stdout-not 7 --timeout 1
if [ $((SECONDS - t0)) -ge 20 ]; then
    echo "    FAIL: kill-after cases took $((SECONDS - t0)) s, the KILL did not fire"
    FAILS=$((FAILS + 1))
fi

echo "--- the compiler could not run"
# timeout itself exits 125 (its own error), 126 (not executable) and 127 (not
# found). All are below 128, so --reject would count them as a rejection.
msg_case "could-not-run: exit 127 fails reject"      1 'could not run the compiler (exit 127)' STUB_CRC=127 STUB_CERR='syntax error\n' -- --reject --stderr-contains 'syntax error'
msg_case "could-not-run: exit 126 fails reject-only" 1 'could not run the compiler (exit 126)' STUB_CRC=126 -- --reject --reject-only --reason r
msg_case "could-not-run: exit 125 fails stdout-not"  1 'could not run the compiler (exit 125)' STUB_CRC=125 -- --stdout-not 7
msg_case "could-not-run: exit 127 fails run mode"    1 'could not run the compiler (exit 127)' STUB_CRC=127 -- --exit 0
msg_case "could-not-run: a bad interpreter gives 127 under --reject" 1 'could not run the compiler (exit 127)' -- --compiler "$W/badgoo" --reject --stderr-contains x
msg_case "could-not-run: exit 1 is still a rejection" 0 'rejected cleanly' STUB_CRC=1 STUB_CERR='syntax error\n' -- --reject --stderr-contains 'syntax error'

# The suite must be able to go red. Run one case with a verdict that is
# certainly wrong (exit 0 compared with want 1) and require the counter to
# move. The counter is restored, so the wrong case does not fail the suite.
echo "--- the suite can fail"
before_fails=$FAILS; before_cases=$CASES
run_case "deliberately wrong verdict" 1 STUB_RC=0 -- --exit 0 >"$W/wrong.log" 2>&1
if [ "$FAILS" -le "$before_fails" ]; then
    echo "run_probe_selftest: FAIL (a case with a wrong verdict did not register; the suite cannot go red)"
    exit 1
fi
FAILS=$before_fails; CASES=$before_cases
echo "    ok:   a wrong expected verdict is counted as a failure"

if [ "$FAILS" -ne 0 ]; then
    echo "run_probe_selftest: FAIL ($FAILS of $CASES cases)"
    exit 1
fi
echo "run_probe_selftest: PASS ($CASES cases)"
exit 0
