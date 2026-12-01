#!/usr/bin/env bash
# Test of tools/bazel_local.sh, run against a stub `bazel` that prints its
# arguments. The PATH is scrubbed: a real bazel or a real tool on the machine
# must not decide the verdict.
set -uo pipefail

here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
wrapper="$here/bazel_local.sh"
tmp="$(mktemp -d)"
trap 'rm -rf "${tmp:-}"' EXIT

stubs="$tmp/bin"
mkdir -p "$stubs"
# The wrapper and host_fingerprint.sh need these real tools, and nothing else.
for real in env bash dirname basename uname getconf sha256sum cut head; do
    ln -s "$(command -v "$real")" "$stubs/$real"
done
bash_bin="$(command -v bash)"

# A stub python3: `lane.py tool-id --gcc PATH` prints a fixed identity that
# names the gcc path it was given, or exits 1 when STUB_NO_TOOLS is set.
printf '#!/bin/sh\n[ -z "$STUB_NO_TOOLS" ] || exit 1\nwhile [ "$#" -gt 0 ]; do [ "$1" = --gcc ] && gcc="$2"; shift; done\necho "gcc=stub $gcc;cppcheck=stub;"\n' >"$stubs/python3"
chmod +x "$stubs/python3"

with_bazel() {
    printf '#!/bin/sh\necho "BAZEL_ARGS: $*"\n' >"$stubs/bazel"
    chmod +x "$stubs/bazel"
}
without_bazel() { rm -f "$stubs/bazel"; }

failures=0
fail() { echo "FAIL: $*" >&2; failures=$((failures + 1)); }

# run_wrapper <env assignments...> -- <wrapper args...>; sets out and rc.
run_wrapper() {
    local envs=()
    while [ "$1" != "--" ]; do envs+=("$1"); shift; done
    shift
    out="$(env -i PATH="$stubs" "${envs[@]}" "$bash_bin" "$wrapper" "$@" 2>&1)"
    rc=$?
}

expect_arg() {
    case "$out" in
        *"$1"*) ;;
        *) fail "$2: missing '$1' in: $out" ;;
    esac
}
expect_no_arg() {
    case "$out" in
        *"$1"*) fail "$2: unexpected '$1' in: $out" ;;
    esac
}

with_bazel

run_wrapper -- test //foo:bar
[ "$rc" -eq 0 ] || fail "plain call exits $rc: $out"
expect_arg "BAZEL_ARGS: test --config=local" "command first, then config"
expect_arg "--action_env=GOO_HOST_FP=" "action_env"
expect_arg "--test_env=GOO_HOST_FP=" "test_env"
expect_arg "//foo:bar" "target passthrough"
expect_no_arg "--repo_env=CC=" "no CC set"
expect_no_arg "--config=host_cc" "no BAZEL_CC set"
expect_no_arg "--nocache_test_results" "NOCACHE unset"

# The two env flags carry one 64-hex value, and it is the host fingerprint.
fp="$(env -i PATH="$stubs" "$bash_bin" "$here/host_fingerprint.sh")"
expect_arg "--action_env=GOO_HOST_FP=$fp" "action_env value equals host fingerprint"
expect_arg "--test_env=GOO_HOST_FP=$fp" "test_env value equals host fingerprint"

# The analyser lanes' tool identity (tools/analysis/lane.py tool-id).
expect_arg "--action_env=GOO_ANALYSIS_FP=gcc=stub /usr/bin/gcc;cppcheck=stub;" "tool identity of the default gcc"
expect_no_arg "--//tools/analysis:gcc=" "no GOO_ANALYSIS_GCC, no gcc flag"
run_wrapper GOO_ANALYSIS_GCC=/usr/bin/gcc-14 -- build //x
expect_arg "--//tools/analysis:gcc=/usr/bin/gcc-14" "GOO_ANALYSIS_GCC reaches the gcc flag"
expect_arg "--action_env=GOO_ANALYSIS_FP=gcc=stub /usr/bin/gcc-14;cppcheck=stub;" "the identity names the lane gcc"
run_wrapper STUB_NO_TOOLS=1 -- build //x
[ "$rc" -eq 0 ] || fail "missing analyser tools exit $rc, want 0 (other targets do not need them): $out"
expect_no_arg "GOO_ANALYSIS_FP" "no identity when the tools are missing"
expect_arg "bazel_local: note: no gcc or cppcheck for the analyser lanes" "missing tools note"
expect_arg "BAZEL_ARGS: build --config=local" "missing analyser tools still run bazel"

# The default toolchain: CC reaches no flag, and one note says so.
run_wrapper CC=gcc-14 -- build //x
[ "$rc" -eq 0 ] || fail "CC=gcc-14 exits $rc: $out"
expect_no_arg "--repo_env=CC=" "CC=gcc-14 under the default toolchain"
expect_no_arg "--config=host_cc" "CC=gcc-14 alone must not select host_cc"
expect_arg "bazel_local: note: CC='gcc-14' does not reach Bazel" "CC=gcc-14 note"
expect_arg "BAZEL_ARGS: build --config=local" "CC=gcc-14 still runs bazel"

run_wrapper CC=tcc -- build //x
[ "$rc" -eq 0 ] || fail "CC=tcc under the default toolchain exits $rc, want 0 (CC is for make): $out"
expect_arg "bazel_local: note: CC='tcc'" "CC=tcc note"
expect_no_arg "--repo_env=CC=" "CC=tcc under the default toolchain"

run_wrapper -- build //x
expect_no_arg "bazel_local: note:" "no CC, no note"

# BAZEL_CC=host: the opt-out, and the closed CC map applies.
run_wrapper BAZEL_CC=host -- build //x
[ "$rc" -eq 0 ] || fail "BAZEL_CC=host exits $rc: $out"
expect_arg "--config=host_cc" "BAZEL_CC=host"
expect_no_arg "--repo_env=CC=" "BAZEL_CC=host with no CC keeps the config's gcc"
expect_no_arg "bazel_local: note:" "BAZEL_CC=host prints no note"

run_wrapper BAZEL_CC=host CC=gcc-14 -- build //x
expect_arg "--config=host_cc --repo_env=CC=/usr/bin/gcc-14" "BAZEL_CC=host CC=gcc-14, config first so CC wins"

run_wrapper BAZEL_CC=host CC=gcc -- build //x
expect_arg "--repo_env=CC=/usr/bin/gcc" "BAZEL_CC=host CC=gcc"

run_wrapper BAZEL_CC=host CC=clang -- build //x
expect_arg "--repo_env=CC=/usr/bin/clang" "BAZEL_CC=host CC=clang"

run_wrapper BAZEL_CC=host "CC=ccache gcc" -- build //x
expect_arg "--repo_env=CC=/usr/bin/gcc" "BAZEL_CC=host CC='ccache gcc'"
expect_no_arg "ccache" "ccache stripped"

run_wrapper BAZEL_CC=host CC=tcc -- build //x
[ "$rc" -eq 2 ] || fail "BAZEL_CC=host CC=tcc exits $rc, want 2"
expect_arg "bazel_local: unknown CC 'tcc'" "BAZEL_CC=host CC=tcc message"
expect_no_arg "BAZEL_ARGS" "BAZEL_CC=host CC=tcc must not reach bazel"

run_wrapper BAZEL_CC=gcc -- build //x
[ "$rc" -eq 2 ] || fail "BAZEL_CC=gcc exits $rc, want 2"
expect_arg "bazel_local: unknown BAZEL_CC 'gcc'" "BAZEL_CC=gcc message"
expect_no_arg "BAZEL_ARGS" "BAZEL_CC=gcc must not reach bazel"

run_wrapper NOCACHE=1 -- test //x
expect_arg "--nocache_test_results" "NOCACHE=1"

run_wrapper NOCACHE=0 -- test //x
expect_no_arg "--nocache_test_results" "NOCACHE=0"

without_bazel
run_wrapper -- test //x
[ "$rc" -eq 2 ] || fail "no bazel exits $rc, want 2"
expect_arg "bazel_local: bazel not found; install bazelisk" "no bazel message"

run_wrapper --
[ "$rc" -eq 2 ] || fail "no command exits $rc, want 2"

if [ "$failures" -ne 0 ]; then
    echo "bazel_local_test: $failures failure(s)" >&2
    exit 1
fi
echo "bazel_local_test: PASS"
