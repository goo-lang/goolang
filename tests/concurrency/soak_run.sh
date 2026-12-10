#!/usr/bin/env bash
# Run one compiled soak fixture N times, as the Make recipes parallel-soak-probe
# and parallel-select-soak-probe did: `timeout 10 ./bin` per run, the exit status
# must be 0 and the stdout must be exactly the expected text, every iteration.
#
# Usage: soak_run.sh --compile-exit F --compile-stderr F --iters N --timeout T
#                    --expect TEXT --bin BIN
#
# The compile is a build action (goo_fixture_build). A compile that failed is a
# red test here, never a skip. The first iteration that fails stops the run and
# names the iteration, as the recipe does.
set -uo pipefail

CEXIT=""; CERR=""; ITERS=""; TIMEOUT=""; EXPECT=""; BIN=""
die() { echo "soak_run: $*" >&2; exit 2; }
while [ $# -gt 0 ]; do
    case "$1" in
        --compile-exit) CEXIT="${2:-}"; shift 2 ;;
        --compile-stderr) CERR="${2:-}"; shift 2 ;;
        --iters) ITERS="${2:-}"; shift 2 ;;
        --timeout) TIMEOUT="${2:-}"; shift 2 ;;
        --expect) EXPECT="${2:-}"; shift 2 ;;
        --bin) BIN="${2:-}"; shift 2 ;;
        *) die "unknown argument '$1'" ;;
    esac
done
for v in ITERS TIMEOUT; do
    case "${!v}" in ''|*[!0-9]*|0) die "--${v,,} needs a positive number" ;; esac
done
[ -n "$EXPECT" ] || die "--expect is required"
[ -r "$CEXIT" ] || die "--compile-exit file '$CEXIT' is not readable"

cexit="$(head -n1 "$CEXIT")"
if [ "$cexit" != "0" ]; then
    echo "soak_run: FAIL the compile exited $cexit"
    [ -r "$CERR" ] && sed 's/^/  compile: /' "$CERR" | head -20
    exit 1
fi
[ -x "$BIN" ] && [ -s "$BIN" ] || { echo "soak_run: FAIL the compile exited 0 and wrote no binary"; exit 1; }

W="$(mktemp -d "${TEST_TMPDIR:-/tmp}/soak.XXXXXX")" || die "mktemp failed"
trap 'rm -rf -- "$W"' EXIT

for ((i = 1; i <= ITERS; i++)); do
    timeout -k 5 "$TIMEOUT" "$BIN" >"$W/out" 2>"$W/err"
    rc=$?
    if [ "$rc" -ne 0 ]; then
        echo "soak_run: FAIL (iter $i exit $rc)"
        sed 's/^/  stderr: /' "$W/err" | head -20
        exit 1
    fi
    out="$(cat "$W/out")"
    if [ "$out" != "$EXPECT" ]; then
        echo "soak_run: FAIL (iter $i got '$out' want '$EXPECT')"
        exit 1
    fi
done
echo "soak_run: PASS ($ITERS iters, output $EXPECT)"
