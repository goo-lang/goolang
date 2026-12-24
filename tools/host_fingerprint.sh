#!/usr/bin/env bash
# Host fingerprint: one sha256 over the version of every host tool that a gate
# reads and Bazel does not hash (spec 6.4, I3).
#
# Usage:
#   tools/host_fingerprint.sh [--list]   print the hash (or its input lines)
#   tools/host_fingerprint.sh --self-test
#
# Why: Bazel hashes a tool by its path and its content only where the tool is
# an input. A tool found on PATH and upgraded in place (same path, new
# version) changes no input hash, so a cached PASS would outlive the upgrade.
# tools/bazel_local.sh passes this hash as GOO_HOST_FP in --action_env and
# --test_env, which makes it an input of every action and test.
set -uo pipefail

# <name>:<version command>. A tool that does not take --version names its own.
TOOLS=(
    "llvm-config:--version"
    "bison:--version"
    "valgrind:--version"
    "cppcheck:--version"
    "clang-tidy:--version"
    "clang:--version"
    "python3:--version"
    "go:version"
    "spin:-V"
    "/usr/bin/time:--version"
    "cmake:--version"
    "make:--version"
    "qemu-arm:--version"
    "qemu-riscv64:--version"
)

# `CC` may carry a ccache prefix. The compiler behind it is what matters.
cc_command() {
    local cc="${CC:-gcc}"
    cc="${cc#ccache }"
    printf '%s\n' "$cc"
}

tool_line() {
    local name="$1" cmd="$2" out
    if ! command -v "$name" >/dev/null 2>&1; then
        printf '%s MISSING\n' "$name"
        return
    fi
    out="$("$name" "$cmd" 2>&1 | head -n 1)"
    printf '%s %s\n' "$name" "$out"
}

lines() {
    local cc entry
    cc="$(cc_command)"
    tool_line "$cc" --version
    for entry in "${TOOLS[@]}"; do
        tool_line "${entry%%:*}" "${entry#*:}"
    done
    printf 'uname-r %s\n' "$(uname -r)"
    printf 'glibc %s\n' "$(getconf GNU_LIBC_VERSION 2>&1)"
}

fingerprint() {
    lines | sha256sum | cut -d' ' -f1
}

self_test() {
    local tmp stubs real fp1 fp2 fp3 fp4 t self listing status=0
    # Resolved here, while PATH is still the real one: the runs below scrub it.
    self="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/$(basename "${BASH_SOURCE[0]}")"
    tmp="$(mktemp -d)"
    trap 'rm -rf "${tmp:-}"' EXIT
    stubs="$tmp/bin"
    mkdir -p "$stubs"

    # The scrubbed PATH holds stubs and the few real tools this script needs.
    # Without the scrub, a tool that appears on the machine would flip this
    # test with no change in the repository.
    for real in uname getconf sha256sum cut head; do
        ln -s "$(command -v "$real")" "$stubs/$real"
    done
    make_stub() {
        printf '#!/bin/sh\necho "%s"\n' "$2" >"$stubs/$1"
        chmod +x "$stubs/$1"
    }
    for t in gcc llvm-config bison valgrind cppcheck clang-tidy clang python3 go spin cmake make qemu-arm qemu-riscv64; do
        make_stub "$t" "$t version 1"
    done

    run() { PATH="$stubs" CC=gcc "$BASH" "$self" "$@"; }

    fp1="$(run)"
    fp2="$(run)"
    if ! [[ "$fp1" =~ ^[0-9a-f]{64}$ ]]; then
        echo "FAIL: output is not 64 hex characters: '$fp1'" >&2
        status=1
    fi
    if [ "$fp1" != "$fp2" ]; then
        echo "FAIL: two calls differ" >&2
        status=1
    fi

    make_stub valgrind "valgrind version 2"
    fp3="$(run)"
    if [ "$fp3" = "$fp1" ]; then
        echo "FAIL: a changed version line left the hash unchanged" >&2
        status=1
    fi

    rm -f "$stubs/valgrind"
    fp4="$(run)"
    if [ "$fp4" = "$fp1" ] || [ "$fp4" = "$fp3" ]; then
        echo "FAIL: a removed tool left the hash unchanged" >&2
        status=1
    fi
    # Captured first: grep -q closing the pipe early would fail pipefail.
    listing="$(run --list)"
    if ! grep -qx 'valgrind MISSING' <<<"$listing"; then
        echo "FAIL: --list does not show 'valgrind MISSING'" >&2
        status=1
    fi

    # ccache prefix must not change the hash.
    if [ "$(PATH="$stubs" CC='ccache gcc' "$BASH" "$self")" != "$fp4" ]; then
        echo "FAIL: a ccache prefix changed the hash" >&2
        status=1
    fi

    [ "$status" -eq 0 ] && echo "host_fingerprint self-test: PASS"
    return "$status"
}

case "${1:-}" in
    --self-test) self_test ;;
    --list) lines ;;
    "") fingerprint ;;
    *) echo "usage: host_fingerprint.sh [--list|--self-test]" >&2; exit 2 ;;
esac
