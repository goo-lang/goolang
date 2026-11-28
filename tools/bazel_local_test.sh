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
expect_no_arg "--nocache_test_results" "NOCACHE unset"

# The two env flags carry one 64-hex value, and it is the host fingerprint.
fp="$(env -i PATH="$stubs" "$bash_bin" "$here/host_fingerprint.sh")"
expect_arg "--action_env=GOO_HOST_FP=$fp" "action_env value equals host fingerprint"
expect_arg "--test_env=GOO_HOST_FP=$fp" "test_env value equals host fingerprint"

run_wrapper CC=gcc-14 -- build //x
expect_arg "--repo_env=CC=/usr/bin/gcc-14" "CC=gcc-14"

run_wrapper CC=gcc -- build //x
expect_arg "--repo_env=CC=/usr/bin/gcc" "CC=gcc"

run_wrapper CC=clang -- build //x
expect_arg "--repo_env=CC=/usr/bin/clang" "CC=clang"

run_wrapper "CC=ccache gcc" -- build //x
expect_arg "--repo_env=CC=/usr/bin/gcc" "CC='ccache gcc'"
expect_no_arg "ccache" "ccache stripped"

run_wrapper CC=tcc -- build //x
[ "$rc" -eq 2 ] || fail "CC=tcc exits $rc, want 2"
expect_arg "bazel_local: unknown CC 'tcc'" "CC=tcc message"
expect_no_arg "BAZEL_ARGS" "CC=tcc must not reach bazel"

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
