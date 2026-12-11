#!/usr/bin/env bash
# The llvm-config of the LLVM download that the Bazel build uses (MODULE.bazel,
# @llvm_toolchain_llvm), for the Make side of the tree.
#
# Usage:
#   tools/hermetic_llvm_config.sh                  print its absolute path
#   tools/hermetic_llvm_config.sh --link-dir <dir> also make <dir>/llvm-config
#                                                  and <dir>/clang symlinks to
#                                                  the download's two tools
#
# WHY. `make lexer-legacy` and every Make rule that compiles against LLVM must
# use the SAME LLVM as the shipped bin/goo, or a cross-build check compares
# two LLVM releases: tools/compiler_differential.sh compares IR text, and the
# IR of LLVM 18 and of LLVM 23 differs. The Makefile calls this script with
# --link-dir build/hermetic when build/hermetic/llvm-config is missing or
# reports a version that is not MODULE.bazel's llvm_version.
#
# <dir>/clang is the compiler of the shipped build, for a Make build that must
# match it in the compiler too: `make CC=build/hermetic/clang
# BUILDDIR=build/diffclang lexer-legacy` (tools/compiler_differential.sh says
# why, and why the build directory must hold no gcc objects).
#
# HOW. `bazel cquery --output=files` gives the path of the file inside the
# repository, relative to the output base, and fetches the repository first
# if it is not there (the first fetch is the 2 GB archive). readlink -f then
# resolves the output-base symlink into Bazel's shared repository contents
# cache, so the link does not depend on this checkout's output base layout.
# llvm-config and clang find their prefix from their own executable, so a
# symlink to either reports the download's include, lib and resource
# directories.
#
# Exit 2 means a tool failed (no bazel, a query failure, no executable file).
set -uo pipefail

die() {
    echo "hermetic_llvm_config: $*" >&2
    exit 2
}

usage="usage: hermetic_llvm_config.sh [--link-dir <dir>]"
dir=""
case "${1:-}" in
    "") ;;
    --link-dir)
        [ "$#" -eq 2 ] || die "$usage"
        dir="$2"
        ;;
    *) die "$usage" ;;
esac

command -v bazel >/dev/null 2>&1 || die "bazel not found; install bazelisk"
cd "$(dirname "${BASH_SOURCE[0]}")/.." || die "cannot enter the repository root"

err="$(mktemp)" || die "mktemp failed"
trap 'rm -f "$err"' EXIT

rel="$(bazel cquery --output=files @llvm_toolchain_llvm//:bin/llvm-config 2>"$err")" || {
    tail -5 "$err" >&2
    die "bazel cquery of @llvm_toolchain_llvm//:bin/llvm-config failed"
}
base="$(bazel info output_base 2>"$err")" || {
    tail -5 "$err" >&2
    die "bazel info output_base failed"
}
rel="$(printf '%s\n' "$rel" | tail -1)"
real="$(readlink -f "$base/$rel")" || die "cannot resolve $base/$rel"  # escape-ok: host tool run by make, resolves the LLVM binary in the output base on purpose
[ -x "$real" ] || die "$real is not an executable file"
"$real" --version >/dev/null 2>&1 || die "$real --version failed"

# link <target> <name>: atomic, so a parallel make that reads <dir>/<name>
# sees the old link or the new one.
link() {
    local tmp="$dir/$2.tmp.$$"
    [ -x "$1" ] || die "$1 is not an executable file"
    ln -sfn "$1" "$tmp" || die "cannot create $tmp"
    mv -fT "$tmp" "$dir/$2" || { rm -f "$tmp"; die "cannot rename $tmp to $dir/$2"; }
}

if [ -n "$dir" ]; then
    mkdir -p "$dir" || die "cannot create $dir"
    # clang first: the Makefile checks llvm-config, so a half-made directory
    # is refreshed on the next make.
    link "$(dirname "$real")/clang" clang
    link "$real" llvm-config
fi
printf '%s\n' "$real"
