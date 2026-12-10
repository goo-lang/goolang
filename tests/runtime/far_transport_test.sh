#!/usr/bin/env bash
# far-transport-test under Bazel (plan Task 9, R71).
#
# Usage: far_transport_test.sh <with_short_tmpdir.sh> <far_transport_test binary>
#
# Two runs of the same binary, and BOTH must pass:
#   1. with the socket directory of tools/with_short_tmpdir.sh;
#   2. the same, with TMPDIR set to a path of 120 bytes or more. That is the
#      shape of Bazel's TEST_TMPDIR. A gate that built its socket path from
#      TMPDIR would pass run 1 and fail run 2.
set -u
WRAP="${1:?usage: far_transport_test.sh <with_short_tmpdir.sh> <binary>}"
BIN="${2:?usage: far_transport_test.sh <with_short_tmpdir.sh> <binary>}"

rc=0
"$WRAP" -- "$BIN" || { echo "far-transport-test: FAIL (short TMPDIR run, exit $?)"; rc=1; }
"$WRAP" --long-tmpdir -- "$BIN" || { echo "far-transport-test: FAIL (long TMPDIR run, exit $?)"; rc=1; }
[ "$rc" -eq 0 ] && echo "far-transport-test: PASS (short and 120-byte TMPDIR)"
exit "$rc"
