#!/usr/bin/env bash
# The local Bazel wrapper (spec 6.4, I3 and I4).
#
# Usage:
#   tools/bazel_local.sh <bazel-command> [args...]
#
# Runs `bazel <command> --config=local ...` with these additions:
#
#   --action_env=GOO_HOST_FP=<fp>  the host fingerprint (tools/host_fingerprint.sh)
#   --test_env=GOO_HOST_FP=<fp>    as an input of every action and every test,
#                                  so a tool upgraded in place re-runs them
#   --config=host_cc               only when BAZEL_CC=host
#   --repo_env=CC=<path>           only when BAZEL_CC=host and CC is set
#
# THE COMPILER IS NOT CC. The default Bazel toolchain is the pinned clang and
# lld of the LLVM download in MODULE.bazel, and CC cannot change it. CC is the
# compiler of the Make rules (`make lexer-legacy`, the unit tests). So a set CC
# with BAZEL_CC unset adds NO flag, and the wrapper prints one note line on
# stderr: a CC that a person meant for Bazel must not be ignored in silence.
#
# BAZEL_CC=host is the one opt-out, for comparison runs: --config=host_cc
# (.bazelrc) selects the host C toolchain and the host llvm-config. CC then
# picks the host compiler through a closed map: gcc -> /usr/bin/gcc, gcc-14 ->
# /usr/bin/gcc-14, clang -> /usr/bin/clang, after a leading `ccache ` is
# stripped. Any other CC is an error that names it: a silent gcc build for
# CC=clang-18 would measure the wrong compiler. CC unset keeps the config's
# /usr/bin/gcc. Any BAZEL_CC other than empty or `host` is an error.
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
case "${BAZEL_CC:-}" in
    "")
        if [ -n "${CC:-}" ]; then
            echo "bazel_local: note: CC='$CC' does not reach Bazel, which builds with the pinned LLVM toolchain (MODULE.bazel). CC applies to the Make rules, for example make lexer-legacy. BAZEL_CC=host selects the host compiler." >&2
        fi
        ;;
    host)
        cc_flags=(--config=host_cc)
        if [ -n "${CC:-}" ]; then
            cc="${CC#ccache }"
            case "$cc" in
                gcc) cc_path=/usr/bin/gcc ;;
                gcc-14) cc_path=/usr/bin/gcc-14 ;;
                clang) cc_path=/usr/bin/clang ;;
                *) die "unknown CC '$CC'" ;;
            esac
            cc_flags+=("--repo_env=CC=$cc_path")
        fi
        ;;
    *) die "unknown BAZEL_CC '$BAZEL_CC'; use BAZEL_CC=host or leave it unset" ;;
esac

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
