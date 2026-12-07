#!/usr/bin/env bash
# Run a command with a SHORT private scratch directory (plan Task 9, R71).
#
# Usage: tools/with_short_tmpdir.sh [--long-tmpdir] -- CMD [ARG...]
#
# Makes `mktemp -d /tmp/goo.XXXXXX` (a private name, so fixed-tmp-lint accepts
# it), replaces the text @TMP@ inside each ARG with that directory, exports it
# as GOO_SHORT_TMPDIR, runs CMD, removes the directory on exit, and returns the
# exit status of CMD.
#
# WHY NOT $TEST_TMPDIR. Under Bazel it sits inside the output base and is far
# longer than the 108-byte sun_path limit of a Unix-domain socket. A 109-byte
# worktree path already broke far-shim-probe on 2026-11-08. sim_sched_test also
# refuses a trace directory of 192 bytes or more.
#
# --long-tmpdir is the control for that claim: it exports TMPDIR as a path of
# 120 bytes or more before it starts CMD. A gate that built its socket path from
# TMPDIR would fail under it. The directory made here ignores TMPDIR because
# the template is an explicit /tmp path.
set -u

long=0
if [ "${1:-}" = "--long-tmpdir" ]; then
    long=1
    shift
fi
if [ "${1:-}" != "--" ]; then
    echo "with_short_tmpdir: usage: with_short_tmpdir.sh [--long-tmpdir] -- CMD [ARG...]" >&2
    exit 2
fi
shift
[ "$#" -ge 1 ] || { echo "with_short_tmpdir: no command" >&2; exit 2; }

# TMPDIR is set BEFORE the directory is made, so a template that follows
# TMPDIR would be caught by --long-tmpdir.
longbase=""
if [ "$long" -eq 1 ]; then
    base="${TEST_TMPDIR:-/tmp}"
    pad="$base/long"
    while [ "${#pad}" -lt 120 ]; do pad="$pad/long_tmpdir_segment"; done
    mkdir -p -- "$pad" || { echo "with_short_tmpdir: cannot make $pad" >&2; exit 2; }
    longbase="$base/long"
    export TMPDIR="$pad"
    echo "with_short_tmpdir: TMPDIR is ${#TMPDIR} bytes" >&2
fi

dir="$(mktemp -d /tmp/goo.XXXXXX)" || { echo "with_short_tmpdir: mktemp failed" >&2; exit 2; }
trap 'rm -rf -- "$dir"; [ -z "$longbase" ] || rm -rf -- "$longbase"' EXIT

# 100 bytes is the bar of the plan: a socket path of 100 bytes or more fails.
# The directory name is 15 bytes, so this fails only if the template stops
# being an explicit short /tmp path.
if [ "${#dir}" -ge 80 ]; then
    echo "with_short_tmpdir: FAIL: scratch directory $dir is ${#dir} bytes, too long for a socket path" >&2
    exit 2
fi

export GOO_SHORT_TMPDIR="$dir"
args=()
for a in "$@"; do args+=("${a//@TMP@/$dir}"); done
"${args[@]}"
exit $?
