#!/usr/bin/env bash
# The local Bazel wrapper (spec 6.4, I3 and I4).
#
# Usage:
#   tools/bazel_local.sh <bazel-command> [args...]
#
# Runs `bazel <command> --config=local ...` with three additions:
#
#   --action_env=GOO_HOST_FP=<fp>  the host fingerprint (tools/host_fingerprint.sh)
#   --test_env=GOO_HOST_FP=<fp>    as an input of every action and every test,
#                                  so a tool upgraded in place re-runs them
#   --repo_env=CC=<path>           from the CC variable, through a closed map
#
# CC maps gcc -> /usr/bin/gcc, gcc-14 -> /usr/bin/gcc-14, clang ->
# /usr/bin/clang. A leading `ccache ` is stripped first. Any other value is an
# error that names it: a silent gcc build for CC=clang-18 would measure the
# wrong compiler. CC unset adds nothing, and .bazelrc pins /usr/bin/gcc.
#
# NOCACHE=1 adds --nocache_test_results, for the uncached comparison runs.
#
# Use it for commands that take build or test flags (build, test, run,
# coverage, aquery). `bazel clean` and `bazel shutdown` take neither.
#
# Exit 2 means the wrapper refused to run bazel.
set -uo pipefail

die() {
    echo "bazel_local: $*" >&2
    exit 2
}

[ "$#" -ge 1 ] || die "usage: bazel_local.sh <bazel-command> [args...]"
command -v bazel >/dev/null 2>&1 || die "bazel not found; install bazelisk"

here="${BASH_SOURCE[0]%/*}"

cc_flags=()
if [ -n "${CC:-}" ]; then
    cc="${CC#ccache }"
    case "$cc" in
        gcc) cc_path=/usr/bin/gcc ;;
        gcc-14) cc_path=/usr/bin/gcc-14 ;;
        clang) cc_path=/usr/bin/clang ;;
        *) die "unknown CC '$CC'" ;;
    esac
    cc_flags=("--repo_env=CC=$cc_path")
fi

fp="$("$here/host_fingerprint.sh")" || die "host_fingerprint.sh failed"

cmd="$1"
shift

extra=()
if [ "${NOCACHE:-0}" = "1" ]; then
    extra+=(--nocache_test_results)
fi

exec bazel "$cmd" --config=local \
    "--action_env=GOO_HOST_FP=$fp" \
    "--test_env=GOO_HOST_FP=$fp" \
    "${cc_flags[@]}" "${extra[@]}" "$@"
