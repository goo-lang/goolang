#!/usr/bin/env bash
# The run test of goo_fixture_test (tools/goo_fixture.bzl): read the result of
# a build action (tools/build_fixture.sh) and check it.
#
#   run_fixture_test.sh --bin B --compile-stderr E --compile-exit X
#       [--expected FILE] [--exit N] [--stdout-contains S] [--stderr-contains S]
#       [--stderr-ignorecase] [--reject] [--run-args 'A B'] [--timeout SECONDS]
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
#
# Exit: 0 pass, 1 the check failed, 2 the harness was misused.
set -uo pipefail

BIN=""; CERR=""; CEXIT=""; EXPECTED=""; WANT_RC=""; STDERR_HAS=""; STDOUT_HAS=""
# 30 s is a hang guard, not a verdict: the Make recipes of the family had no
# timeout, so a fixture that runs for seconds under load must not turn red.
TIMEOUT=30; REJECT=0; IGNORECASE=0; RUN_ARGS=""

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
        --run-args)        RUN_ARGS="$2"; shift 2 ;;
        --timeout)         TIMEOUT="$2"; shift 2 ;;
        *) echo "run_fixture_test: unknown argument '$1'"; exit 2 ;;
    esac
done

for req in BIN CERR CEXIT; do
    if [ -z "${!req}" ]; then echo "run_fixture_test: --${req,,} is required"; exit 2; fi
done
[ -e "$BIN" ]   || { echo "run_fixture_test: '$BIN' does not exist"; exit 2; }
[ -r "$CERR" ]  || { echo "run_fixture_test: '$CERR' is not readable"; exit 2; }
[ -r "$CEXIT" ] || { echo "run_fixture_test: '$CEXIT' is not readable"; exit 2; }
cexit="$(cat "$CEXIT")"
case "$cexit" in ''|*[!0-9]*) echo "run_fixture_test: malformed compile exit '$cexit'"; exit 2 ;; esac

if [ "$REJECT" -eq 1 ] && [ -z "$STDERR_HAS" ]; then
    echo "run_fixture_test: --reject requires --stderr-contains"; exit 2
fi
if [ "$REJECT" -eq 0 ] && [ -z "$EXPECTED" ] && [ -z "$WANT_RC" ] && [ -z "$STDERR_HAS" ] && [ -z "$STDOUT_HAS" ]; then
    echo "run_fixture_test: no assertion given"; exit 2
fi
if [ -n "$EXPECTED" ] && [ ! -r "$EXPECTED" ]; then
    echo "run_fixture_test: expected file '$EXPECTED' is missing"; exit 2
fi
if [ -n "$WANT_RC" ]; then
    case "$WANT_RC" in ''|*[!0-9]*) echo "run_fixture_test: malformed --exit '$WANT_RC'"; exit 2 ;; esac
fi
for s in "$STDERR_HAS" "$STDOUT_HAS"; do
    if [ -n "$s" ] && ! printf '%s' "$s" | grep -q '[^[:space:]]'; then
        echo "run_fixture_test: a whitespace-only substring matches anything"; exit 2
    fi
done

name="$(basename "$BIN" .bin)"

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
    if [ -s "$BIN" ]; then
        echo "run_fixture_test: FAIL $name (emitted a binary despite the error)"; exit 1
    fi
    if grep -qiE "Module verification failed|LLVM ERROR" "$CERR"; then
        echo "run_fixture_test: FAIL $name (invalid IR reached the LLVM verifier instead of a clean rejection)"
        head -20 "$CERR"; exit 1
    fi
    if ! stderr_match "$CERR"; then
        echo "run_fixture_test: FAIL $name (wrong or missing diagnostic; wanted '$STDERR_HAS')"
        head -20 "$CERR"; exit 1
    fi
    echo "run_fixture_test: PASS $name (rejected cleanly)"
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
timeout -k 5 "$TIMEOUT" "$work/$name.run" $RUN_ARGS >"$work/stdout" 2>"$work/stderr"
rc=$?

if [ "$rc" -eq 124 ]; then echo "run_fixture_test: FAIL $name (timeout after ${TIMEOUT}s)"; exit 1; fi

if [ -n "$EXPECTED" ] && ! diff -u "$EXPECTED" "$work/stdout" > "$work/diff"; then
    echo "run_fixture_test: FAIL $name (output mismatch)"
    head -20 "$work/diff"; exit 1
fi
want="${WANT_RC:-0}"
if [ "$rc" -ne "$want" ]; then
    echo "run_fixture_test: FAIL $name (exit $rc, wanted $want)"; exit 1
fi
if [ -n "$STDOUT_HAS" ] && ! grep -qF -- "$STDOUT_HAS" "$work/stdout"; then
    echo "run_fixture_test: FAIL $name (stdout lacks '$STDOUT_HAS')"; exit 1
fi
if [ -n "$STDERR_HAS" ] && ! stderr_match "$work/stderr"; then
    echo "run_fixture_test: FAIL $name (stderr lacks '$STDERR_HAS')"; exit 1
fi
echo "run_fixture_test: PASS $name"
exit 0
