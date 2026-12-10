#!/usr/bin/env bash
# One multi-process NNG gate under Bazel (Task 9, family 6). The Make recipes
# far-halo-probe, far-stencil-r2-probe and far-collective-probe did (and
# far-jacobi-probe, which stays in Make, still does): compile, (near mode, grep -qx true), then scripts/far-probe.sh BIN 2, once
# or twice. This script does the same on the fixture that goo_fixture_build made.
#
# Usage: far_probe_test.sh --compile-exit F --compile-stderr F --bin B
#            --probe far-probe.sh --refusal-check far_refusal_check.sh --world N --runs N [--near]
#
# The recipe's near check is `grep -qx true`, which passes when ANY line is
# exactly "true". It is kept as is: a stricter check would be a different gate.
set -uo pipefail

CEXIT=""; CERR=""; BIN=""; PROBE=""; CHECK=""; WORLD=""; RUNS=""; NEAR=0
die() { echo "far_probe_test: $*" >&2; exit 2; }
while [ $# -gt 0 ]; do
    case "$1" in
        --compile-exit) CEXIT="${2:-}"; shift 2 ;;
        --compile-stderr) CERR="${2:-}"; shift 2 ;;
        --bin) BIN="${2:-}"; shift 2 ;;
        --probe) PROBE="${2:-}"; shift 2 ;;
        --refusal-check) CHECK="${2:-}"; shift 2 ;;
        --world) WORLD="${2:-}"; shift 2 ;;
        --runs) RUNS="${2:-}"; shift 2 ;;
        --near) NEAR=1; shift ;;
        *) die "unknown argument '$1'" ;;
    esac
done
for v in WORLD RUNS; do
    case "${!v}" in ''|*[!0-9]*|0) die "--${v,,} needs a positive number" ;; esac
done
[ -r "$CEXIT" ] || die "--compile-exit file '$CEXIT' is not readable"
[ -r "$PROBE" ] || die "--probe '$PROBE' is not readable"
[ -r "$CHECK" ] || die "--refusal-check '$CHECK' is not readable"

# The red control of the 107-byte socket refusal runs first (R113).
bash "$CHECK" probe "$PROBE" || { echo "far_probe_test: FAIL (socket path refusal control)"; exit 1; }

cexit="$(head -n1 "$CEXIT")"
if [ "$cexit" != "0" ]; then
    echo "far_probe_test: FAIL the compile exited $cexit"
    [ -r "$CERR" ] && sed 's/^/  compile: /' "$CERR" | head -20
    exit 1
fi
[ -x "$BIN" ] && [ -s "$BIN" ] || { echo "far_probe_test: FAIL the compile exited 0 and wrote no binary"; exit 1; }

if [ "$NEAR" -eq 1 ]; then
    near="$(mktemp "${TEST_TMPDIR:-/tmp}/near.XXXXXX")" || die "mktemp failed"
    trap 'rm -f -- "$near"' EXIT
    timeout -k 5 30 "$BIN" near > "$near"
    rc=$?
    if [ "$rc" -ne 0 ] || ! grep -qx "true" "$near"; then
        echo "far_probe_test: FAIL (near mode diverged from the serial reference, exit $rc)"
        sed 's/^/  near: /' "$near" | head -20
        exit 1
    fi
fi

for ((i = 1; i <= RUNS; i++)); do
    bash "$PROBE" "$BIN" "$WORLD" || { echo "far_probe_test: FAIL (far-probe run $i of $RUNS)"; exit 1; }
done
echo "far_probe_test: PASS ($WORLD ranks, $RUNS run(s))"
