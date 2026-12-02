#!/usr/bin/env bash
# cache_key_changed.sh BASE_REV [--workflow FILE]
# cache_key_changed.sh --self-test
#
# Exit 0 when HEAD changes a file that the Bazel repository-cache key hashes,
# 1 when it changes none of them, 2 on an error.
#
# Why: bazel.yml proves that a pull request downloads nothing, with
# --repository_disable_download on the cache that main saved. A pull request
# that changes a key file (a new LLVM pin, a new sysroot lock) has a new key,
# and no cache can hold its new download until main saves one. The proof is
# then red for a reason that is not a defect, and the real `bazel test //...`
# step after it never runs. That step asks this script, and skips only the
# proof when a key file changed.
#
# The key files are read from the `repository-cache:` list of the setup-bazel
# step in the workflow, so that list stays the only source: a file added to
# the key is a file this script checks, with no second list to drift.
set -uo pipefail

# key_files WORKFLOW: the `- path` lines of the first `repository-cache: |`
# block. Exit 2 when the block is absent or empty.
key_files() {
    local out
    out="$(awk '
        /^[[:space:]]*repository-cache:[[:space:]]*\|[[:space:]]*$/ { f = 1; next }
        f && /^[[:space:]]*-[[:space:]]+[^[:space:]]+[[:space:]]*$/ {
            sub(/^[[:space:]]*-[[:space:]]+/, ""); sub(/[[:space:]]*$/, ""); print; next
        }
        f { exit }' "$1")" || return 2
    [ -n "$out" ] || { echo "cache_key_changed: no repository-cache list in $1" >&2; return 2; }
    printf '%s\n' "$out"
}

check() {  # BASE WORKFLOW
    local base="$1" wf="$2" files
    [ -r "$wf" ] || { echo "cache_key_changed: cannot read $wf" >&2; return 2; }
    git rev-parse -q --verify "$base^{commit}" >/dev/null ||
        { echo "cache_key_changed: unknown base revision $base" >&2; return 2; }
    files="$(key_files "$wf")" || return 2
    local -a list
    mapfile -t list <<<"$files"
    local changed
    changed="$(git diff --name-only "$base" HEAD -- "${list[@]}")" ||
        { echo "cache_key_changed: git diff failed" >&2; return 2; }
    if [ -n "$changed" ]; then
        echo "cache_key_changed: the cache key changes ($(echo "$changed" | tr '\n' ' '))"
        return 0
    fi
    echo "cache_key_changed: no cache key file changes (${list[*]})"
    return 1
}

self_test() {
    # No machine state: a fixed PATH and a scratch repository. GIT_DIR is
    # unset, because a hook exports it and `git init` would then write into
    # the real repository.
    PATH=/usr/bin:/bin
    export PATH
    unset GIT_DIR GIT_WORK_TREE GIT_INDEX_FILE
    local t fails=0 checks=0 rc out
    t="$(mktemp -d)" || exit 2
    # shellcheck disable=SC2064  # expand now: $t is a local
    trap "rm -rf '$t'" EXIT
    expect() {  # name want-rc want-text rc out
        checks=$((checks + 1))
        if [ "$4" -ne "$2" ] || ! grep -qF -- "$3" <<<"$5"; then
            echo "FAIL  $1 (exit $4, wanted $2; output: $5)"; fails=$((fails + 1))
        else
            echo "PASS  $1"
        fi
    }
    (
        cd "$t" && git init -q . && git config user.email t@t && git config user.name t &&
            mkdir -p wf third_party/llvm &&
            printf 'steps:\n  - uses: x\n    with:\n      repository-cache: |\n        - MODULE.bazel\n        - MODULE.bazel.lock\n        - third_party/llvm/sysroot_lock.bzl\n      bazelrc: "x"\n' >wf/w.yml &&
            printf 'empty:\n  repository-cache: |\n  other: 1\n' >wf/empty.yml &&
            echo a >MODULE.bazel && echo a >MODULE.bazel.lock && echo a >third_party/llvm/sysroot_lock.bzl &&
            echo a >other.txt && git add -A && git -c commit.gpgsign=false commit -q -m base
    ) || { echo "self-test: cannot make the scratch repository"; exit 2; }
    local self
    self="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/$(basename "${BASH_SOURCE[0]}")"
    run() { out="$(cd "$t" && bash "$self" "$@" 2>&1)"; rc=$?; }
    commit() { (cd "$t" && git add -A && git -c commit.gpgsign=false commit -q -m "$1"); }

    run HEAD --workflow wf/w.yml
    expect "no change: exit 1" 1 "no cache key file changes" "$rc" "$out"

    echo b >"$t/other.txt"; commit other
    run HEAD~1 --workflow wf/w.yml
    expect "a file outside the key: exit 1" 1 "no cache key file changes" "$rc" "$out"

    echo b >"$t/MODULE.bazel"; commit module
    run HEAD~1 --workflow wf/w.yml
    expect "MODULE.bazel changes: exit 0, named" 0 "MODULE.bazel" "$rc" "$out"

    echo b >"$t/third_party/llvm/sysroot_lock.bzl"; commit lock
    run HEAD~1 --workflow wf/w.yml
    expect "the last list entry is read: exit 0" 0 "sysroot_lock.bzl" "$rc" "$out"

    run HEAD~3 --workflow wf/w.yml
    expect "a base several commits back sees all changes" 0 "MODULE.bazel third_party/llvm/sysroot_lock.bzl" "$rc" "$out"

    run no-such-rev --workflow wf/w.yml
    expect "an unknown base: exit 2" 2 "unknown base revision" "$rc" "$out"

    run HEAD --workflow wf/empty.yml
    expect "an empty key list: exit 2" 2 "no repository-cache list" "$rc" "$out"

    run HEAD --workflow wf/missing.yml
    expect "a missing workflow: exit 2" 2 "cannot read" "$rc" "$out"

    # A check that is skipped must not pass unseen.
    local expected_checks=8
    [ "$checks" -eq "$expected_checks" ] ||
        { echo "FAIL  checks that ran: $checks, expected $expected_checks"; fails=$((fails + 1)); }
    echo "cache_key_changed self-test: $((checks - fails)) of $checks checks passed"
    [ "$fails" -eq 0 ]
}

main() {
    if [ "${1:-}" = --self-test ]; then self_test; exit $?; fi
    [ $# -ge 1 ] || { echo "usage: cache_key_changed.sh BASE_REV [--workflow FILE] | --self-test" >&2; exit 2; }
    local base="$1" wf=".github/workflows/bazel.yml"
    shift
    while [ $# -gt 0 ]; do
        case "$1" in
            --workflow) [ $# -ge 2 ] || { echo "cache_key_changed: --workflow needs a value" >&2; exit 2; }; wf="$2"; shift 2 ;;
            *) echo "cache_key_changed: unknown argument $1" >&2; exit 2 ;;
        esac
    done
    check "$base" "$wf"
}
main "$@"
