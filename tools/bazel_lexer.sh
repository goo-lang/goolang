#!/usr/bin/env bash
# The recipe of `make lexer`: build the compiler and the runtime archives with
# Bazel, then install both where Make and every gate expect them (spec D5,
# section 5.3; plan Task 8).
#
# Usage (the Makefile is the only caller):
#   tools/bazel_lexer.sh <compiler-dest> <runtime-dest> <sim-runtime-dest>
#
# Environment, set by the Makefile from its own variables:
#   GOO_VERSION  the version to stamp; becomes --//src/compiler:version
#   WERROR       "-Werror" (the default) or empty; empty becomes
#                --config=nowerror, the Bazel form of `make WERROR=`
#   CC           set only when the person set CC for make. Under the default
#                toolchain it does not reach Bazel and tools/bazel_local.sh
#                prints a note; under BAZEL_CC=host it is mapped through that
#                script's closed list, and any other value is refused
#   BAZEL_CC     empty (the pinned LLVM toolchain) or `host` (--config=host_cc)
#
# INSTALL ONLY ON A DIFFERENCE. Each output is copied only when `cmp -s`
# reports that it differs from the destination. An unchanged binary keeps its
# mtime, so a second `make lexer` re-triggers no Make rule that lists
# $(COMPILER) or $(RUNTIME_LIB) as a prerequisite. A COPY, never a symlink: a
# symlink into bazel-out changes under the next Bazel build, and a gate that
# holds the path across a rebuild would see a different file.
#
# ATOMIC REPLACE. The copy goes to a temporary file beside the destination,
# then `mv` renames it into place. A gate that runs at the same time sees the
# old file or the new one, never half of one.
#
# Exit 2 means this script refused to run (bad arguments, an unknown WERROR
# value, no version); tools/bazel_local.sh also exits 2 for an unknown CC or a
# missing bazel. Any other non-zero status is Bazel's.
set -uo pipefail

die() {
    echo "bazel_lexer: $*" >&2
    exit 2
}

[ "$#" -eq 3 ] || die "usage: bazel_lexer.sh <compiler-dest> <runtime-dest> <sim-runtime-dest>"
compiler_dest="$1"
runtime_dest="$2"
sim_runtime_dest="$3"

here="${BASH_SOURCE[0]%/*}"

[ -n "${GOO_VERSION:-}" ] || die "GOO_VERSION is empty; src/compiler/version.bzl must hold a line GOO_VERSION = \"x.y.z\""

werror_flags=()
case "${WERROR--Werror}" in
    -Werror) ;;
    '') werror_flags=(--config=nowerror) ;;
    *) die "unknown WERROR '$WERROR'; use the default (-Werror) or WERROR= (empty)" ;;
esac

targets=(//src/compiler:goo //src/runtime:goo_runtime_archive //src/runtime:goo_runtime_sim_archive)

"$here/bazel_local.sh" build "${werror_flags[@]}" \
    "--//src/compiler:version=$GOO_VERSION" "${targets[@]}" || exit $?

# bazel-bin is the directory of the configuration just built. `bazel info`
# reads it from Bazel itself, so a --symlink_prefix in user.bazelrc cannot send
# this script to a stale bazel-bin symlink.
# --config=host_cc has its own output directory (.bazelrc, --platform_suffix),
# so `bazel info` must see the same config as the build.
info_flags=()
if [ "${BAZEL_CC:-}" = host ]; then
    info_flags=(--config=host_cc)
fi
bin_dir="$(bazel info "${info_flags[@]}" bazel-bin 2>/dev/null)" || die "bazel info bazel-bin failed"
[ -d "$bin_dir" ] || die "bazel info bazel-bin printed '$bin_dir', which is not a directory"

# install_if_differ <source> <destination> <mode>
install_if_differ() {
    local src="$1" dst="$2" mode="$3" tmp
    [ -f "$src" ] || die "Bazel reported success but $src does not exist"
    if [ -f "$dst" ] && cmp -s "$src" "$dst"; then
        return 0
    fi
    mkdir -p "$(dirname "$dst")" || die "cannot create the directory of $dst"
    tmp="$dst.tmp.$$"
    if ! install -m "$mode" "$src" "$tmp"; then
        rm -f "$tmp"
        die "cannot copy $src to $tmp"
    fi
    if ! mv -f "$tmp" "$dst"; then
        rm -f "$tmp"
        die "cannot rename $tmp to $dst"
    fi
    echo "bazel_lexer: installed $dst"
}

install_if_differ "$bin_dir/src/compiler/goo" "$compiler_dest" 0755
install_if_differ "$bin_dir/src/runtime/libgoo_runtime.a" "$runtime_dest" 0644
install_if_differ "$bin_dir/src/runtime/libgoo_runtime_sim.a" "$sim_runtime_dest" 0644
