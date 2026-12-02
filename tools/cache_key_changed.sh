#!/usr/bin/env bash
# cache_key_changed.sh BASE_REV [--workflow FILE]
# cache_key_changed.sh --check-workflows [DIR]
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
#
# --check-workflows guards the other half. Every setup-bazel step carries
# `cache-version: 1-${{ hashFiles(<the repository-cache list>) }}`, so the
# restore prefix of setup-bazel holds the pin hash and its prefix fallback can
# only match a cache with the same pins (bazel.yml explains the 2026-12-02
# defect). If the two lists drift apart, the fallback returns in silence. This
# mode fails on any step whose two lists differ, and on a count of zero steps.
# A step is found by a `- uses: bazel-contrib/setup-bazel@` line. A separate
# count of every `uses: bazel-contrib/setup-bazel@` line must equal the number
# of steps found, so a step written in another form fails the check.
#
# The default mode also reports a change of the `cache-version:` lines of the
# workflow: that is a new key too, with no key file changed.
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
    # The key definition itself: setup-bazel puts cache-version in the key.
    local cv_base cv_head
    cv_head="$(grep -E '^[[:space:]]*cache-version:' "$wf")"
    if git cat-file -e "$base:$wf" 2>/dev/null; then
        cv_base="$(git show "$base:$wf" | grep -E '^[[:space:]]*cache-version:')"
    else
        cv_base="<no $wf at $base>"
    fi
    if [ "$cv_base" != "$cv_head" ]; then
        echo "cache_key_changed: the cache key changes (the cache-version in $wf changes)"
        return 0
    fi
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

# check_workflows [DIR]: exit 0 when every setup-bazel step in DIR/*.yml has a
# cache-version whose hashFiles() arguments equal its repository-cache list,
# in the same order. Exit 1 on a disagreement or on zero steps, 2 on an error.
check_workflows() {
    local dir="${1:-.github/workflows}" f out rc steps=0 bad=0 n
    [ -d "$dir" ] || { echo "cache_key_changed: no directory $dir" >&2; return 2; }
    local -a files=()
    for f in "$dir"/*.yml; do [ -e "$f" ] && files+=("$f"); done
    [ "${#files[@]}" -gt 0 ] || { echo "cache_key_changed: no workflow files in $dir" >&2; return 2; }
    for f in "${files[@]}"; do
        out="$(awk '
            function strip(s) { gsub(/^[ \t]+|[ \t]+$/, "", s); gsub(/^["\x27]|["\x27]$/, "", s); return s }
            function finish(   msg) {
                if (!inst) return
                inst = 0; steps++
                if (cvline == 0) msg = "no cache-version"
                else if (hf == "") msg = "cache-version at line " cvline " has no hashFiles"
                else if (hf != repo) msg = "cache-version at line " cvline " hashes [" hf "] but repository-cache is [" repo "]"
                if (msg != "") print "BAD " FILENAME ":" start ": " msg
            }
            FNR == 1 { finish() }
            {
                line = $0
                match(line, /^[ \t]*/); ind = RLENGTH
                blank = (line ~ /^[ \t]*(#.*)?$/)
            }
            inst && !blank && ind <= dash && (line ~ /^[ \t]*-[ \t]/ || ind < dash) { finish() }
            !inst && line ~ /^[ \t]*-[ \t]+uses:[ \t]*bazel-contrib\/setup-bazel@/ {
                inst = 1; start = FNR; dash = ind; cvline = 0; hf = ""; repo = ""; inrepo = 0; next
            }
            inst {
                if (inrepo && line ~ /^[ \t]*-[ \t]+[^ \t]+[ \t]*$/) {
                    e = line; sub(/^[ \t]*-[ \t]+/, "", e); repo = repo (repo == "" ? "" : " ") strip(e); next
                }
                inrepo = 0
                if (line ~ /^[ \t]*repository-cache:[ \t]*\|[ \t]*$/) { inrepo = 1; next }
                if (line ~ /^[ \t]*cache-version:/) {
                    cvline = FNR
                    if (match(line, /hashFiles\([^)]*\)/)) {
                        a = substr(line, RSTART + 10, RLENGTH - 11)
                        k = split(a, parts, ",")
                        for (i = 1; i <= k; i++) hf = hf (i > 1 ? " " : "") strip(parts[i])
                    }
                }
            }
            END { finish(); print "STEPS " steps + 0 }
        ' "$f")" || { echo "cache_key_changed: awk failed on $f" >&2; return 2; }
        n="$(sed -n 's/^STEPS //p' <<<"$out")"
        steps=$((steps + n))
        if grep -q '^BAD ' <<<"$out"; then
            grep '^BAD ' <<<"$out" | sed 's/^BAD /cache_key_changed: /'
            bad=$((bad + $(grep -c '^BAD ' <<<"$out")))
        fi
    done
    # The parser finds a step only by a "- uses:" line. Count every `uses:`
    # line of the action as well, so a step in another form ("- name:" first)
    # fails here instead of escaping the check.
    local uses
    uses="$({ grep -hcE 'uses:[[:space:]]*bazel-contrib/setup-bazel@' "${files[@]}" || [ $? -eq 1 ]; } | awk '{ n += $1 } END { print n + 0 }')" \
        || { echo "cache_key_changed: could not count the uses: lines in $dir" >&2; return 2; }
    if [ "$uses" -ne "$steps" ]; then
        echo "cache_key_changed: $uses setup-bazel uses: lines but $steps parsed step(s); write each step as '- uses: bazel-contrib/setup-bazel@...'"
        return 1
    fi
    if [ "$steps" -eq 0 ]; then
        echo "cache_key_changed: no setup-bazel step in $dir (a count of zero is not a pass)"
        return 1
    fi
    if [ "$bad" -gt 0 ]; then
        echo "cache_key_changed: $bad of $steps setup-bazel steps disagree"
        return 1
    fi
    echo "cache_key_changed: $steps setup-bazel steps checked, every cache-version matches its repository-cache"
    return 0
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

    # A new cache-version is a new key, with no key file changed: the PR that
    # adds the pin hash to the key restores nothing, so its proof must skip.
    sed -i 's/^    with:$/    with:\n      cache-version: 1-x/' "$t/wf/w.yml"; commit cache-version
    run HEAD~1 --workflow wf/w.yml
    expect "a changed cache-version: exit 0, named" 0 "the cache-version in wf/w.yml changes" "$rc" "$out"
    run HEAD --workflow wf/w.yml
    expect "the same cache-version: exit 1" 1 "no cache key file changes" "$rc" "$out"

    # --check-workflows: scratch workflow directories.
    cw_step() {  # cache-version-line-or-empty entry...
        local cv="$1"; shift
        printf '  - uses: bazel-contrib/setup-bazel@abc # 0.19.0\n    with:\n      bazelisk-cache: true\n'
        [ -z "$cv" ] || printf '      cache-version: %s\n' "$cv"
        printf '      repository-cache: |\n'
        local e; for e in "$@"; do printf '        - %s\n' "$e"; done
        printf '      cache-save: false\n'
    }
    local good="1-\${{ hashFiles('MODULE.bazel', 'MODULE.bazel.lock', 'third_party/llvm/sysroot_lock.bzl') }}"
    local L1=MODULE.bazel L2=MODULE.bazel.lock L3=third_party/llvm/sysroot_lock.bzl
    mkdir -p "$t/cw/agree" "$t/cw/nocv" "$t/cw/diff" "$t/cw/order" "$t/cw/zero" "$t/cw/nohash" "$t/cw/named"
    { printf 'jobs:\n a:\n  steps:\n'; cw_step "$good" $L1 $L2 $L3; printf '  - run: x\n'; cw_step "$good" $L1 $L2 $L3; } >"$t/cw/agree/a.yml"
    { printf 'jobs:\n a:\n  steps:\n'; cw_step "$good" $L1 $L2 $L3; cw_step "" $L1 $L2 $L3; } >"$t/cw/nocv/a.yml"
    { printf 'jobs:\n a:\n  steps:\n'; cw_step "$good" $L1 $L2 $L3; cw_step "$good" $L1 $L2; } >"$t/cw/diff/a.yml"
    { printf 'jobs:\n a:\n  steps:\n'; cw_step "$good" $L1 $L3 $L2; } >"$t/cw/order/a.yml"
    { printf 'jobs:\n a:\n  steps:\n  - run: x\n'; } >"$t/cw/zero/a.yml"
    { printf 'jobs:\n a:\n  steps:\n'; cw_step "1" $L1 $L2 $L3; } >"$t/cw/nohash/a.yml"

    run --check-workflows cw/agree
    expect "workflows agree: exit 0, counted" 0 "2 setup-bazel steps checked" "$rc" "$out"

    run --check-workflows cw/nocv
    expect "a step without cache-version: exit 1, file and line" 1 "a.yml:13: no cache-version" "$rc" "$out"

    run --check-workflows cw/nohash
    expect "a cache-version without hashFiles: exit 1" 1 "a.yml:4: cache-version at line 7 has no hashFiles" "$rc" "$out"

    run --check-workflows cw/diff
    expect "a different list: exit 1, file and line" 1 "a.yml:13: cache-version at line 16 hashes" "$rc" "$out"

    run --check-workflows cw/order
    expect "a different order: exit 1" 1 "a.yml:4: cache-version at line 7 hashes" "$rc" "$out"

    run --check-workflows cw/zero
    expect "zero steps: exit 1, not a pass" 1 "a count of zero is not a pass" "$rc" "$out"

    # A step whose `uses:` is not on the dash line ("- name: ..." first) is not
    # parsed. The independent count of `uses:` lines must catch it, or such a
    # step would carry any cache-version, or none, without a finding.
    { printf 'jobs:\n a:\n  steps:\n'; cw_step "$good" $L1 $L2 $L3
      printf '  - name: named\n    uses: bazel-contrib/setup-bazel@abc\n    with:\n      cache-save: false\n'; } >"$t/cw/named/a.yml"
    run --check-workflows cw/named
    expect "a step the parser does not read: exit 1" 1 "2 setup-bazel uses: lines but 1 parsed step(s)" "$rc" "$out"

    run --check-workflows cw/missing
    expect "a missing directory: exit 2" 2 "no directory" "$rc" "$out"

    # A check that is skipped must not pass unseen.
    local expected_checks=18
    [ "$checks" -eq "$expected_checks" ] ||
        { echo "FAIL  checks that ran: $checks, expected $expected_checks"; fails=$((fails + 1)); }
    echo "cache_key_changed self-test: $((checks - fails)) of $checks checks passed"
    [ "$fails" -eq 0 ]
}

main() {
    if [ "${1:-}" = --self-test ]; then self_test; exit $?; fi
    if [ "${1:-}" = --check-workflows ]; then check_workflows "${2:-}"; exit $?; fi
    [ $# -ge 1 ] || { echo "usage: cache_key_changed.sh BASE_REV [--workflow FILE] | --check-workflows [DIR] | --self-test" >&2; exit 2; }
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
