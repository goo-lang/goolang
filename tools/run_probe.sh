#!/usr/bin/env bash
# Compile one .goo fixture, run it, and check the result.
#
# This MIRRORS scripts/run_golden.sh's run_one_fixture contract deliberately,
# so the Make side and the Bazel side cannot disagree about what a fixture
# means. Every guard below exists because that file already learned it:
#
#   - exit status is taken with `rc=$?` directly off the invocation, never
#     through a pipe or $(...), so a hang, an abort and a clean exit stay
#     distinguishable;
#   - rc 124 is ALWAYS a timeout failure, never compared against an expected
#     exit code;
#   - an expected exit code must be pure digits, or it is a malformed
#     assertion rather than a silently skipped check;
#   - a stderr substring must contain a non-space character, because
#     `grep -qF ""` matches anything.
#
# One guard is new here. run_golden.sh discovers its assertions from sidecar
# FILES, so a fixture always has at least an .expected.txt. Here they arrive as
# ARGUMENTS, so a target can be declared with none at all -- which would
# compile, run, and assert nothing while reporting PASS. That is refused.
#
# Assertion flags added for the recipes that the first flags could not state
# (task 8, ruling D1 = A). None of them changes what an older flag means.
#
#   --stdout-equals LIT   stdout is exactly LIT plus one newline, byte for byte
#   --stderr-contains S   repeatable: every value must be found
#   --stderr-regex ERE    repeatable: every pattern must match (honours -i flag)
#   --stderr-excludes S   repeatable: no value may be found (fixed string)
#   --compile-stderr-excludes S
#                         repeatable: no value may be found in the COMPILE
#                         stderr (fixed string; --stderr-ignorecase applies).
#                         Every other --stderr-* flag reads the stderr of the
#                         program RUN. Checked after a good compile, before
#                         the run. Not an assertion on its own. Refused with
#                         --reject (which checks the compile stderr with the
#                         --stderr-* flags) and with --stdout-not.
#   --exit-nonzero        the run exits with a code that is not 0, not 124 and
#                         below 128 (R61(a): 128 or more is a signal)
#   --compile-timeout S   seconds the COMPILE may take (positive integer, default
#                         30). Separate from --timeout, which bounds only
#                         the program run. Exit 124 from the compile is a FAIL
#                         ("compiler hung") in every mode, never a rejection.
#   --stdout-not V        passes when the compile fails or the output is not V
#   --reject-only         a --reject with no diagnostic; needs --reason TEXT
#
# Exit: 0 pass, 1 the probe failed, 2 the harness was misused.
set -uo pipefail

COMPILER=""; ARCHIVE=""; GOOROOT_DIR=""; SRC=""
EXPECTED=""; WANT_RC=""; STDOUT_HAS=""
GOOFLAGS_IN=""; TIMEOUT=10; COMPILE_TIMEOUT=30; REJECT=0; IGNORECASE=0
STDERR_HAS=(); STDERR_RE=(); STDERR_NOT=(); COMPILE_NOT=()
STDOUT_EQ=""; STDOUT_EQ_SET=0; EXIT_NONZERO=0
STDOUT_NOT=""; STDOUT_NOT_SET=0; REJECT_ONLY=0; REASON=""

while [ $# -gt 0 ]; do
    case "$1" in
        --compiler)        COMPILER="$2"; shift 2 ;;
        --archive)         ARCHIVE="$2"; shift 2 ;;
        --gooroot)         GOOROOT_DIR="$2"; shift 2 ;;
        --src)             SRC="$2"; shift 2 ;;
        --expected)        EXPECTED="$2"; shift 2 ;;
        --exit)            WANT_RC="$2"; shift 2 ;;
        --stderr-contains) [ $# -ge 2 ] || { echo "run_probe: --stderr-contains needs a value"; exit 2; }
                           STDERR_HAS+=("$2"); shift 2 ;;
        --stderr-regex)    [ $# -ge 2 ] || { echo "run_probe: --stderr-regex needs a value"; exit 2; }
                           STDERR_RE+=("$2"); shift 2 ;;
        --stderr-excludes) [ $# -ge 2 ] || { echo "run_probe: --stderr-excludes needs a value"; exit 2; }
                           STDERR_NOT+=("$2"); shift 2 ;;
        --compile-stderr-excludes) [ $# -ge 2 ] || { echo "run_probe: --compile-stderr-excludes needs a value"; exit 2; }
                           COMPILE_NOT+=("$2"); shift 2 ;;
        --stdout-equals)   [ $# -ge 2 ] || { echo "run_probe: --stdout-equals needs a value"; exit 2; }
                           STDOUT_EQ="$2"; STDOUT_EQ_SET=1; shift 2 ;;
        --stdout-not)      [ $# -ge 2 ] || { echo "run_probe: --stdout-not needs a value"; exit 2; }
                           STDOUT_NOT="$2"; STDOUT_NOT_SET=1; shift 2 ;;
        --exit-nonzero)    EXIT_NONZERO=1; shift ;;
        --reject-only)     REJECT_ONLY=1; shift ;;
        --reason)          [ $# -ge 2 ] || { echo "run_probe: --reason needs a value"; exit 2; }
                           REASON="$2"; shift 2 ;;
        --stdout-contains) STDOUT_HAS="$2"; shift 2 ;;
        --gooflags)        GOOFLAGS_IN="$2"; shift 2 ;;
        --timeout)         TIMEOUT="$2"; shift 2 ;;
        --compile-timeout) [ $# -ge 2 ] || { echo "run_probe: --compile-timeout needs a value"; exit 2; }
                           COMPILE_TIMEOUT="$2"; shift 2 ;;
        --stderr-ignorecase) IGNORECASE=1; shift ;;
        --reject)          REJECT=1; shift ;;
        *) echo "run_probe: unknown argument '$1'"; exit 2 ;;
    esac
done

for req in COMPILER ARCHIVE SRC; do
    if [ -z "${!req}" ]; then echo "run_probe: --${req,,} is required"; exit 2; fi
done
[ -x "$COMPILER" ] || { echo "run_probe: compiler '$COMPILER' is not executable"; exit 2; }
[ -r "$ARCHIVE" ]  || { echo "run_probe: archive '$ARCHIVE' is not readable"; exit 2; }
[ -r "$SRC" ]      || { echo "run_probe: source '$SRC' is not readable"; exit 2; }

# --stderr-ignorecase exists because the Makefile recipes assert with
# `grep -qi`, and a case-SENSITIVE match here would be a DIFFERENT assertion
# than the probe it mirrors. Measured 2026-08-30: strindex-reject-probe greps
# case-insensitively for "error" and the compiler prints "Error", so the
# sensitive form failed on a probe that passes under make. Matching the
# recipe's own mode is what keeps the two sides comparable.
# Prints the first stderr assertion that does not hold and returns 1. Prints
# nothing and returns 0 when every one holds. A value is a fixed string for
# --stderr-contains and --stderr-excludes, and an ERE for --stderr-regex.
stderr_check() {
    local f="$1" v gi="" ge=-E
    [ "$IGNORECASE" -eq 1 ] && { gi=-i; ge=-Ei; }
    for v in "${STDERR_HAS[@]}"; do
        if ! grep -qF $gi -- "$v" "$f"; then STDERR_WHY="wanted '$v'"; return 1; fi
    done
    for v in "${STDERR_RE[@]}"; do
        if ! grep -q $ge -- "$v" "$f"; then STDERR_WHY="wanted a match of '$v'"; return 1; fi
    done
    for v in "${STDERR_NOT[@]}"; do
        if grep -qF $gi -- "$v" "$f"; then STDERR_WHY="found forbidden '$v'"; return 1; fi
    done
    return 0
}
STDERR_WHY=""
HAS_STDERR_CHECK=0
if [ "${#STDERR_HAS[@]}" -gt 0 ] || [ "${#STDERR_RE[@]}" -gt 0 ] || [ "${#STDERR_NOT[@]}" -gt 0 ]; then
    HAS_STDERR_CHECK=1
fi

# A reject probe must name the diagnostic it expects. "the compile failed" is
# satisfied by a compiler that crashes, a missing file, or a typo in the
# fixture name -- naming the message is what makes it an assertion about the
# language rather than about the build.
#
# --reject-only is the one way out: a recipe that names no diagnostic (it
# asserts the rejection and the absence of verifier noise only) is carried
# verbatim, and --reason must say why, so the gap is written down.
# An exact --stderr-contains alone, a regex, or both name a diagnostic.
# --stderr-excludes alone does not: it says what the message is not.
named_diag=$(( ${#STDERR_HAS[@]} + ${#STDERR_RE[@]} ))
if [ "$REJECT_ONLY" -eq 1 ]; then
    if [ "$REJECT" -ne 1 ]; then echo "run_probe: --reject-only needs --reject"; exit 2; fi
    if [ "$HAS_STDERR_CHECK" -eq 1 ]; then
        echo "run_probe: --reject-only names no diagnostic, so it cannot combine with a --stderr-* assertion"; exit 2
    fi
    if ! grep -q '[^[:space:]]' <<<"$REASON"; then
        echo "run_probe: --reject-only needs a non-blank --reason"; exit 2
    fi
elif [ -n "$REASON" ]; then
    echo "run_probe: --reason is only for --reject-only"; exit 2
elif [ "$REJECT" -eq 1 ] && [ "$named_diag" -eq 0 ]; then
    echo "run_probe: --reject requires --stderr-contains or --stderr-regex (or --reject-only with --reason)"
    exit 2
fi

# A reject probe already checks the compile stderr with the --stderr-* flags.
# --stdout-not passes on a failed compile and runs nothing to judge otherwise.
if [ "${#COMPILE_NOT[@]}" -gt 0 ]; then
    if [ "$REJECT" -eq 1 ]; then
        echo "run_probe: --compile-stderr-excludes cannot combine with --reject (use --stderr-excludes)"; exit 2
    fi
    if [ "$STDOUT_NOT_SET" -eq 1 ]; then
        echo "run_probe: --compile-stderr-excludes cannot combine with --stdout-not"; exit 2
    fi
fi

# The run-side assertions mean nothing on a compile that must fail, and a
# silently ignored assertion is the vacuous pass this runner exists to refuse.
if [ "$REJECT" -eq 1 ]; then
    if [ "$EXIT_NONZERO" -eq 1 ] || [ "$STDOUT_EQ_SET" -eq 1 ] || [ "$STDOUT_NOT_SET" -eq 1 ]; then
        echo "run_probe: --exit-nonzero, --stdout-equals and --stdout-not are run assertions and cannot combine with --reject"
        exit 2
    fi
fi
if [ "$EXIT_NONZERO" -eq 1 ] && [ -n "$WANT_RC" ]; then
    echo "run_probe: --exit-nonzero and --exit conflict"
    exit 2
fi
# --stdout-not is its own mode (pass on a failed compile), so another run
# assertion beside it would be judged on a run that may never happen.
if [ "$STDOUT_NOT_SET" -eq 1 ]; then
    if [ -n "$EXPECTED" ] || [ -n "$WANT_RC" ] || [ -n "$STDOUT_HAS" ] || [ "$STDOUT_EQ_SET" -eq 1 ] \
        || [ "$EXIT_NONZERO" -eq 1 ] || [ "$HAS_STDERR_CHECK" -eq 1 ]; then
        echo "run_probe: --stdout-not cannot combine with another assertion"
        exit 2
    fi
fi

# A probe that asserts nothing passes vacuously. Refuse it.
if [ "$REJECT" -eq 0 ] && [ -z "$EXPECTED" ] && [ -z "$WANT_RC" ] && [ "$HAS_STDERR_CHECK" -eq 0 ] \
    && [ -z "$STDOUT_HAS" ] && [ "$STDOUT_EQ_SET" -eq 0 ] && [ "$STDOUT_NOT_SET" -eq 0 ] && [ "$EXIT_NONZERO" -eq 0 ]; then
    echo "run_probe: no assertion given (need --expected, --exit, --exit-nonzero, --stdout-contains, --stdout-equals, --stdout-not or a --stderr-* flag)"
    exit 2
fi
if [ -n "$EXPECTED" ] && [ ! -r "$EXPECTED" ]; then
    echo "run_probe: expected file '$EXPECTED' is missing"
    exit 2
fi
if [ -n "$WANT_RC" ]; then
    case "$WANT_RC" in ''|*[!0-9]*) echo "run_probe: malformed --exit '$WANT_RC'"; exit 2 ;; esac
fi
for s in "$STDOUT_HAS"; do
    if [ -n "$s" ] && ! grep -q '[^[:space:]]' <<<"$s"; then
        echo "run_probe: a whitespace-only substring matches anything"; exit 2
    fi
done
# A repeatable value that is empty or blank matches anything (the old single
# --stderr-contains read an empty value as "not given"; no caller passes one,
# and for a flag that was given the stricter reading is a refusal).
for s in "${STDERR_HAS[@]}" "${STDERR_RE[@]}" "${STDERR_NOT[@]}" "${COMPILE_NOT[@]}"; do
    if ! grep -q '[^[:space:]]' <<<"$s"; then
        echo "run_probe: an empty or whitespace-only --stderr-* or --compile-stderr-excludes value matches anything"; exit 2
    fi
    # grep reads each line of a pattern as a separate pattern, so a newline
    # makes one assertion an OR of two.
    case "$s" in *$'\n'*)
        echo "run_probe: a --stderr-* or --compile-stderr-excludes value must be one line"; exit 2 ;;
    esac
done
for s in "${STDERR_RE[@]}"; do
    # grep exits 2 for a pattern it cannot read; 0 and 1 are both a valid ERE.
    grep -qE -- "$s" </dev/null 2>/dev/null
    if [ $? -eq 2 ]; then echo "run_probe: '$s' is not a valid extended regex"; exit 2; fi
    # A pattern that matches the empty line (`a|`, `z*`) matches any stderr.
    if grep -qE -- "$s" <<<""; then
        echo "run_probe: '$s' matches an empty line, so it matches anything"; exit 2
    fi
done
if [ "$STDOUT_EQ_SET" -eq 1 ] && ! grep -q '[^[:space:]]' <<<"$STDOUT_EQ"; then
    echo "run_probe: an empty or whitespace-only --stdout-equals value is refused"; exit 2
fi
if [ "$STDOUT_NOT_SET" -eq 1 ] && ! grep -q '[^[:space:]]' <<<"$STDOUT_NOT"; then
    echo "run_probe: an empty or whitespace-only --stdout-not value is refused"; exit 2
fi

# A zero, negative or non-numeric limit would make `timeout` disable itself or
# fail with an exit code that reads as a hang, so it is refused up front.
case "$COMPILE_TIMEOUT" in
    ''|*[!0-9]*|0|0[0-9]*) echo "run_probe: --compile-timeout must be a positive integer (seconds), got '$COMPILE_TIMEOUT'"; exit 2 ;;
esac

base="$(basename "$SRC" .goo)"
work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT

export GOO_RUNTIME="$ARCHIVE"
[ -n "$GOOROOT_DIR" ] && export GOOROOT="$GOOROOT_DIR"

# `timeout` with no -k waits as long as the child ignores SIGTERM, so a stuck
# process would run until the Bazel size limit. -k sends KILL after the grace
# period. RUN_PROBE_KILL_AFTER exists for the self-test, which cannot wait 5 s a
# case.
KILL_AFTER="${RUN_PROBE_KILL_AFTER:-5}"

# True when `timeout` stopped the command: rc 124 (TERM worked), or rc 137 (KILL
# was needed) after the limit had passed. A 137 inside the limit is a signal
# that killed the command by itself, for example the OOM killer, and stays one.
# usage: timed_out RC START_SECONDS LIMIT
timed_out() {
    [ "$1" -eq 124 ] && return 0
    [ "$1" -eq 137 ] && [ $((SECONDS - $2)) -ge "$3" ] && return 0
    return 1
}

t_start=$SECONDS
# shellcheck disable=SC2086
timeout -k "$KILL_AFTER" "$COMPILE_TIMEOUT" "$COMPILER" "$SRC" -o "$work/$base" $GOOFLAGS_IN >"$work/cout" 2>"$work/cerr"
crc=$?

# 124 is below 128, so --reject would take a hung compile for a clean rejection
# and --stdout-not would pass it as a failed compile. A hang is a FAIL in every
# mode. A compiler that exits 124 by itself looks the same to us, and is
# reported the same way, as the run side does for rc 124.
if timed_out "$crc" "$t_start" "$COMPILE_TIMEOUT"; then
    echo "run_probe: FAIL $base (compiler hung: no exit after ${COMPILE_TIMEOUT}s)"
    head -20 "$work/cerr"
    exit 1
fi

# `timeout` itself exits 125 (its own error), 126 (command not executable) and
# 127 (command not found). They are below 128, so --reject would take them for
# a clean rejection. The compiler never ran, so no mode can judge it.
if [ "$crc" -ge 125 ] && [ "$crc" -le 127 ]; then
    echo "run_probe: FAIL $base (could not run the compiler (exit $crc))"
    head -20 "$work/cerr"
    exit 1
fi

if [ "$REJECT" -eq 1 ]; then
    # Four assertions, and the fourth is the one that distinguishes a language
    # rejection from a compiler crash. Both give a non-zero exit.
    if [ "$crc" -eq 0 ]; then
        echo "run_probe: FAIL $base (compiled cleanly; it must be rejected)"
        exit 1
    fi
    if [ -e "$work/$base" ]; then
        echo "run_probe: FAIL $base (emitted a binary despite the error)"
        exit 1
    fi
    if grep -qiE "Module verification failed|LLVM ERROR" "$work/cerr"; then
        echo "run_probe: FAIL $base (invalid IR reached the LLVM verifier instead of a clean rejection)"
        head -20 "$work/cerr"
        exit 1
    fi
    # R61(a): a compiler killed by a signal exits 128 or more. That is a
    # crash, not a rejection. Only the new --reject-only path enforces it:
    # the older reject targets keep the verdict they had.
    if [ "$REJECT_ONLY" -eq 1 ] && [ "$crc" -ge 128 ]; then
        echo "run_probe: FAIL $base (compiler stopped by a signal: exit $crc, R61(a))"
        head -20 "$work/cerr"
        exit 1
    fi
    if ! stderr_check "$work/cerr"; then
        echo "run_probe: FAIL $base (wrong or missing diagnostic; $STDERR_WHY)"
        head -20 "$work/cerr"
        exit 1
    fi
    if [ "$REJECT_ONLY" -eq 1 ]; then
        echo "run_probe: PASS $base (rejected cleanly; reject-only: $REASON)"
    else
        echo "run_probe: PASS $base (rejected cleanly)"
    fi
    exit 0
fi

# --stdout-not: pass when the compile fails or the output differs. Verifier
# noise fails either way, and a compile or run that dies by a signal is a
# crash, not a verdict (stricter than the recipe, which read only the output).
if [ "$STDOUT_NOT_SET" -eq 1 ]; then
    if grep -qiE "Module verification failed|LLVM ERROR" "$work/cerr"; then
        echo "run_probe: FAIL $base (invalid IR reached the LLVM verifier)"
        head -20 "$work/cerr"
        exit 1
    fi
    if [ "$crc" -ge 128 ]; then
        echo "run_probe: FAIL $base (compiler stopped by a signal: exit $crc, R61(a))"
        exit 1
    fi
    if [ "$crc" -ne 0 ]; then
        echo "run_probe: PASS $base (compile failed, so no output equals '$STDOUT_NOT')"
        exit 0
    fi
    t_start=$SECONDS
    timeout -k "$KILL_AFTER" "$TIMEOUT" "$work/$base" >"$work/stdout" 2>"$work/stderr"
    rc=$?
    if timed_out "$rc" "$t_start" "$TIMEOUT"; then echo "run_probe: FAIL $base (timeout after ${TIMEOUT}s)"; exit 1; fi
    if [ "$rc" -ge 128 ]; then echo "run_probe: FAIL $base (run stopped by a signal: exit $rc, R61(a))"; exit 1; fi
    # $(...) drops trailing newlines, as the recipe's own comparison does.
    if [ "$(cat "$work/stdout")" = "$STDOUT_NOT" ]; then
        echo "run_probe: FAIL $base (output equals '$STDOUT_NOT'; the program must not print it)"
        exit 1
    fi
    echo "run_probe: PASS $base (output differs from '$STDOUT_NOT')"
    exit 0
fi

if [ "$crc" -ne 0 ]; then
    echo "run_probe: FAIL $base (compile/link)"
    head -20 "$work/cerr"
    exit 1
fi

# The compile stderr is a different stream from the run stderr that
# stderr_check reads below. A recipe that greps the compile output for noise
# (iface-parse-probe) is only the same check when this reads $work/cerr.
gi=""; [ "$IGNORECASE" -eq 1 ] && gi=-i
for s in "${COMPILE_NOT[@]}"; do
    if grep -qF $gi -- "$s" "$work/cerr"; then
        echo "run_probe: FAIL $base (compile stderr holds forbidden '$s')"
        head -20 "$work/cerr"
        exit 1
    fi
done

t_start=$SECONDS
timeout -k "$KILL_AFTER" "$TIMEOUT" "$work/$base" >"$work/stdout" 2>"$work/stderr"
rc=$?

# Always a timeout, never compared against --exit.
if timed_out "$rc" "$t_start" "$TIMEOUT"; then echo "run_probe: FAIL $base (timeout after ${TIMEOUT}s)"; exit 1; fi

if [ -n "$EXPECTED" ] && [ "$(cat "$work/stdout")" != "$(cat "$EXPECTED")" ]; then
    echo "run_probe: FAIL $base (output mismatch)"
    diff -u "$EXPECTED" "$work/stdout" | head -20
    exit 1
fi
if [ "$EXIT_NONZERO" -eq 1 ]; then
    # 124 was refused above. 128 or more is a signal (R61(a)), never a verdict.
    if [ "$rc" -eq 0 ] || [ "$rc" -ge 128 ]; then
        echo "run_probe: FAIL $base (exit code: got $rc, want non-zero and below 128)"
        head -10 "$work/stderr"
        exit 1
    fi
else
    want="${WANT_RC:-0}"
    if [ "$rc" -ne "$want" ]; then
        echo "run_probe: FAIL $base (exit code: got $rc, want $want)"
        head -10 "$work/stderr"
        exit 1
    fi
fi
if [ "$STDOUT_EQ_SET" -eq 1 ]; then
    # Byte for byte: LIT and ONE newline. A file compare, not $(...), because
    # command substitution drops trailing newlines and spaces would hide.
    printf '%s\n' "$STDOUT_EQ" > "$work/stdout.want"
    if ! cmp -s "$work/stdout.want" "$work/stdout"; then
        echo "run_probe: FAIL $base (stdout is not exactly '$STDOUT_EQ' plus one newline)"
        diff <(od -c "$work/stdout.want") <(od -c "$work/stdout") | head -10
        exit 1
    fi
fi
if [ -n "$STDOUT_HAS" ] && ! grep -qF -- "$STDOUT_HAS" "$work/stdout"; then
    echo "run_probe: FAIL $base (stdout does not contain '$STDOUT_HAS')"
    head -10 "$work/stdout"; exit 1
fi
if [ "$HAS_STDERR_CHECK" -eq 1 ] && ! stderr_check "$work/stderr"; then
    echo "run_probe: FAIL $base (stderr: $STDERR_WHY)"
    head -10 "$work/stderr"; exit 1
fi

echo "run_probe: PASS $base"
exit 0
