#!/usr/bin/env bash
# far-shim-probe under Bazel (Task 9, family 6): the golden run of
# examples/far_shim_probe.goo with its OWN socket, as the Make recipe does.
#
# Usage: far_shim_test.sh <run_fixture_test.sh> [run_fixture_test.sh args...]
#        far_shim_test.sh --refusal-check <far_refusal_check.sh> <run_fixture_test.sh> [args...]
#
# The socket sits in `mktemp -d /tmp/gfar.XXXXXX`, never under TMPDIR: a
# Unix-domain socket path holds 107 bytes and Bazel's TEST_TMPDIR alone is 151
# (a 109-byte worktree path already broke this gate on 2026-11-08).
# GFAR_TMPROOT exists only so that far_refusal_check.sh can force a long root.
set -uo pipefail
if [ "${1:-}" = "--refusal-check" ]; then
    # The red control of the 107-byte refusal runs first (R113). It calls this
    # script again WITHOUT the flag, so the control cannot recurse.
    bash "${2:?--refusal-check needs a script}" shim "$0" || { echo "far_shim_test: FAIL (socket path refusal control)"; exit 1; }
    shift 2
fi
RFT="${1:?usage: far_shim_test.sh [--refusal-check C] <run_fixture_test.sh> [args...]}"
shift

dir="$(mktemp -d "${GFAR_TMPROOT:-/tmp}/gfar.XXXXXX")" || { echo "far_shim_test: FAIL: mktemp failed"; exit 1; }
trap 'rm -rf -- "$dir"' EXIT
sock="$dir/shim.sock"
if [ "${#sock}" -gt 107 ]; then
    echo "far_shim_test: FAIL: socket path ${#sock} bytes is over the 107-byte sun_path limit: $sock"
    exit 1
fi
echo "far_shim_test: socket path is ${#sock} bytes"
bash "$RFT" "$@" --run-args "ipc://$sock"
