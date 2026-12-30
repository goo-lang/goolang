#!/usr/bin/env bash
# cache_key_changed.sh BASE_REV [--workflow FILE]   (FILE: the action file by default)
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
# step in the composite action, so that list stays the only source: a file added to
# the key is a file this script checks, with no second list to drift.
#
# --check-workflows guards the other half. The one setup-bazel step lives in
# the composite action .github/actions/setup-bazel-cached/action.yml, and its
# `cache-version: 1-${{ hashFiles(<the repository-cache list>) }}` puts the
# pin hash into the restore prefix of setup-bazel, so its prefix fallback can
# only match a cache with the same pins (bazel.yml explains the 2026-12-02
# defect). If the two lists drift apart, the fallback returns in silence. The
# mode fails when:
#   - a workflow file uses bazel-contrib/setup-bazel directly (that step
#     would bypass the key);
#   - the action file does not hold exactly one setup-bazel step, or its two
#     lists differ;
#   - no workflow uses the composite action (a count of zero is not a pass);
#   - not exactly one step saves the caches, its workflow runs on an event
#     other than a push to main (a save from a pull request uses the budget of
#     main's caches), or it names no disk cache;
#   - the disk-cache names are not all equal (a cache under a name that nobody
#     saves is only slow, never red);
#   - a workflow writes a cache input in a form that this script does not read,
#     or the action saves by default or does not pass an input on.
# DIR is the workflows directory. The action file is
# DIR/../actions/setup-bazel-cached/action.yml.
#
# The default mode also reports a change of the `cache-version:` line of the
# action file: that is a new key too, with no key file changed.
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
    git rev-parse -q --verify "$base^{commit}" >/dev/null ||  # escape-ok: verifies a commit SHA, not a path lookup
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

# parse_steps FILE: print one `BAD file:line: why` line for each setup-bazel
# step whose hashFiles() arguments differ from its repository-cache list (in
# order) or that has no cache-version, then `STEPS n`. A step is found by a
# `- uses: bazel-contrib/setup-bazel@` line.
parse_steps() {
    awk '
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
        ' "$1"
}

# check_workflows [DIR]: see the header. Exit 0 when sound, 1 on a finding,
# 2 on an error.
check_workflows() {
    local dir="${1:-.github/workflows}" act f out n bad=0 uses
    [ -d "$dir" ] || { echo "cache_key_changed: no directory $dir" >&2; return 2; }
    act="$dir/../actions/setup-bazel-cached/action.yml"
    [ -r "$act" ] || { echo "cache_key_changed: cannot read $act" >&2; return 2; }
    local -a files=()
    for f in "$dir"/*.yml "$dir"/*.yaml; do [ -e "$f" ] && files+=("$f"); done
    [ "${#files[@]}" -gt 0 ] || { echo "cache_key_changed: no workflow files in $dir" >&2; return 2; }

    # (a) no workflow bypasses the action.
    for f in "${files[@]}"; do
        if grep -qE 'uses:[[:space:]]*bazel-contrib/setup-bazel@' "$f"; then
            echo "cache_key_changed: $f: uses bazel-contrib/setup-bazel directly; use ./.github/actions/setup-bazel-cached"
            bad=$((bad + 1))
        fi
    done

    # (b) the action holds exactly one step, and its two lists agree.
    out="$(parse_steps "$act")" || { echo "cache_key_changed: awk failed on $act" >&2; return 2; }
    n="$(sed -n 's/^STEPS //p' <<<"$out")"
    # The parser finds a step only by a "- uses:" line. An independent count
    # of every `uses:` line catches a step in another form.
    uses="$(grep -cE 'uses:[[:space:]]*bazel-contrib/setup-bazel@' "$act")"
    if [ "$uses" -ne "$n" ]; then
        echo "cache_key_changed: $act: $uses setup-bazel uses: lines but $n parsed step(s); write the step as '- uses: bazel-contrib/setup-bazel@...'"
        return 1
    fi
    if [ "$n" -ne 1 ]; then
        echo "cache_key_changed: $act must hold exactly one setup-bazel step, found $n"
        return 1
    fi
    if grep -q '^BAD ' <<<"$out"; then
        grep '^BAD ' <<<"$out" | sed 's/^BAD /cache_key_changed: /'
        bad=$((bad + 1))
    fi

    # (c) the action is used, so (a) and (b) guard something.
    local users=0 c
    for f in "${files[@]}"; do
        c="$(grep -cE 'uses:[[:space:]]*\./\.github/actions/setup-bazel-cached([[:space:]]|$)' "$f")" || [ $? -eq 1 ] ||
            { echo "cache_key_changed: could not read $f" >&2; return 2; }
        users=$((users + c))
    done
    if [ "$users" -eq 0 ]; then
        echo "cache_key_changed: no workflow uses ./.github/actions/setup-bazel-cached (a count of zero is not a pass)"
        return 1
    fi

    # (d) one saver, on a push to main only, and one disk-cache name for all.
    local saver on_block names input
    # The rules below read `key: value` lines. Another form, for example
    # `with: {cache-save: true}` or an expression, is refused and not passed unread.
    out="$(grep -nE 'cache-save|disk-cache' "${files[@]}" /dev/null |
        grep -vE ':[0-9]+:[[:space:]]*(#|(cache-save: (true|false)|disk-cache: [A-Za-z0-9_-]+)[[:space:]]*(#.*)?$)')"
    if [ -n "$out" ]; then
        sed 's/^/cache_key_changed: write each cache input on its own line, with a literal value: /' <<<"$out"
        bad=$((bad + 1))
    fi
    # The action saves nothing by default, and it passes its inputs on.
    for input in disk-cache cache-save; do
        out="$(awk -v key="  $input:" '$0 == key { f = 1; next } /^( ? ?)[a-z]/ { f = 0 } f && $1 == "default:" { print $2 }' "$act")" || return 2
        if [ "$out" != "'false'" ]; then
            echo "cache_key_changed: $act: the default of $input must be 'false'"
            bad=$((bad + 1))
        fi
        if ! grep -qE "^[[:space:]]+$input: \\$\{\{ inputs\.$input \}\}[[:space:]]*$" "$act"; then
            echo "cache_key_changed: $act: must pass $input: \${{ inputs.$input }}"
            bad=$((bad + 1))
        fi
    done
    saver="$(awk '/^[[:space:]]*cache-save:/ && $2 != "false" { print FILENAME }' "${files[@]}")" || return 2
    c="$(grep -c . <<<"$saver")" || [ $? -eq 1 ] || return 2
    if [ "$c" -ne 1 ]; then
        echo "cache_key_changed: exactly one job must save the caches, found $c"
        bad=$((bad + 1))
    else
        # The whole block is compared, so a form that is not known is refused and
        # not passed unread.
        on_block="$(awk '/^on:/ { f = 1; next } /^[^ #]/ { f = 0 } f && !/^ *(#|$)/' "$saver")" || return 2
        if [ "$on_block" != $'  push:\n    branches: [main]' ]; then
            echo "cache_key_changed: $saver: the job that saves the caches must run on a push to main only"
            bad=$((bad + 1))
        fi
        # The default of the action is no disk cache, so a missing name saves none.
        if ! grep -qE '^[[:space:]]*disk-cache:' "$saver"; then
            echo "cache_key_changed: $saver: the job that saves the caches names no disk cache"
            bad=$((bad + 1))
        fi
    fi
    names="$(awk '/^[[:space:]]*disk-cache:/ { print $2 }' "${files[@]}" | LC_ALL=C sort -u)" || return 2
    if [[ "$names" == *$'\n'* ]]; then
        echo "cache_key_changed: every disk-cache name must be the same, found: ${names//$'\n'/ }"
        bad=$((bad + 1))
    fi

    if [ "$bad" -gt 0 ]; then
        echo "cache_key_changed: $bad finding(s)"
        return 1
    fi
    echo "cache_key_changed: 1 setup-bazel step in the action, $users uses of it, its cache-version matches its repository-cache, one saver, disk cache '$names'"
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

    # The default workflow path is the composite action file.
    mkdir -p "$t/.github/actions/setup-bazel-cached"
    cp "$t/wf/w.yml" "$t/.github/actions/setup-bazel-cached/action.yml"; commit action
    run HEAD~1
    expect "default path is the action file, new at base: exit 0" 0 "the cache-version in .github/actions/setup-bazel-cached/action.yml changes" "$rc" "$out"
    run HEAD
    expect "default path is the action file, key list read: exit 1" 1 "no cache key file changes (MODULE.bazel MODULE.bazel.lock third_party/llvm/sysroot_lock.bzl)" "$rc" "$out"

    # --check-workflows: scratch trees. DIR is a workflows directory, and the
    # action file is DIR/../actions/setup-bazel-cached/action.yml.
    cw_step() {  # cache-version-line-or-empty entry...
        local cv="$1"; shift
        printf '  - uses: bazel-contrib/setup-bazel@abc # 0.19.0\n    with:\n      bazelisk-cache: true\n'
        [ -z "$cv" ] || printf '      cache-version: %s\n' "$cv"
        printf '      repository-cache: |\n'
        local e; for e in "$@"; do printf '        - %s\n' "$e"; done
        printf '      disk-cache: ${{ inputs.disk-cache }}\n      cache-save: ${{ inputs.cache-save }}\n'
    }
    cw_action() {  # case cache-version-or-empty entry...  (one setup-bazel step)
        local c="$1"; shift
        mkdir -p "$t/cw/$c/actions/setup-bazel-cached" "$t/cw/$c/workflows"
        { printf "name: x\ninputs:\n  disk-cache:\n    default: 'false'\n  cache-save:\n    default: 'false'\nruns:\n  using: composite\n  steps:\n"; cw_step "$@"; } >"$t/cw/$c/actions/setup-bazel-cached/action.yml"
    }
    cw_wf() {  # case: a workflow with one reader, and a workflow with the saver
        printf 'on:\n  pull_request:\njobs:\n a:\n  steps:\n  - uses: ./.github/actions/setup-bazel-cached\n    with:\n      disk-cache: d # note\n      cache-save: false\n' >"$t/cw/$1/workflows/ci.yml"
        printf 'on:\n  push:\n    branches: [main]\njobs:\n a:\n  steps:\n  - uses: ./.github/actions/setup-bazel-cached\n    with:\n      disk-cache: d\n      cache-save: true\n' >"$t/cw/$1/workflows/main.yml"
    }
    cw_edit() {  # case file sed-expression: change one fixture, and prove that it changed
        local f="$t/cw/$1/workflows/$2"
        sed "$3" "$f" >"$f.tmp" || return 1
        ! cmp -s "$f" "$f.tmp" || { echo "FAIL  the fixture $1 did not change"; fails=$((fails + 1)); }
        mv "$f.tmp" "$f"
    }
    local good="1-\${{ hashFiles('MODULE.bazel', 'MODULE.bazel.lock', 'third_party/llvm/sysroot_lock.bzl') }}"
    local L1=MODULE.bazel L2=MODULE.bazel.lock L3=third_party/llvm/sysroot_lock.bzl c
    for c in agree direct nocv nohash diff order two zero named nocomposite nosaver twosavers prsaver inlineon anybranch savernocache inlinewith savedefault saveliteral othername exprname; do cw_action $c "$good" $L1 $L2 $L3; cw_wf $c; done
    cw_action nocv ""  $L1 $L2 $L3
    cw_action nohash "1" $L1 $L2 $L3
    cw_action diff "$good" $L1 $L2
    cw_action order "$good" $L1 $L3 $L2
    { cat "$t/cw/two/actions/setup-bazel-cached/action.yml"; cw_step "$good" $L1 $L2 $L3; } >"$t/cw/two/a.tmp"
    mv "$t/cw/two/a.tmp" "$t/cw/two/actions/setup-bazel-cached/action.yml"
    printf 'name: x\nruns:\n  using: composite\n  steps:\n  - run: x\n' >"$t/cw/zero/actions/setup-bazel-cached/action.yml"
    printf 'name: x\nruns:\n  using: composite\n  steps:\n  - name: n\n    uses: bazel-contrib/setup-bazel@abc\n' >"$t/cw/named/actions/setup-bazel-cached/action.yml"
    printf 'jobs:\n a:\n  steps:\n  - uses: bazel-contrib/setup-bazel@abc\n' >>"$t/cw/direct/workflows/ci.yml"
    printf 'jobs:\n a:\n  steps:\n  - run: x\n' >"$t/cw/nocomposite/workflows/ci.yml"
    cp "$t/cw/nocomposite/workflows/ci.yml" "$t/cw/nocomposite/workflows/main.yml"
    cw_edit nosaver main.yml 's/cache-save: true/cache-save: false/'
    cw_edit twosavers ci.yml 's/cache-save: false/cache-save: true/'
    cw_edit prsaver main.yml 's/^  push:/  push:\n  pull_request:/'
    cw_edit othername ci.yml 's/disk-cache: d/disk-cache: e/'
    for c in ci.yml main.yml; do cw_edit exprname $c 's/disk-cache: d/disk-cache: ${{ github.workflow }}/'; done
    cw_edit inlineon main.yml 's/^on:/on: [push, pull_request]/; /^  push:/d'
    cw_edit anybranch main.yml '/branches:/d'
    cw_edit savernocache main.yml '/disk-cache:/d'
    cw_edit inlinewith ci.yml 's/^    with:/    with: {disk-cache: d, cache-save: true}/; /^      /d'
    local act=../actions/setup-bazel-cached/action.yml
    cw_edit savedefault $act "/^  cache-save:/,/default:/s/'false'/'true'/"
    cw_edit saveliteral $act 's/cache-save: ${{.*/cache-save: true/'
    mkdir -p "$t/cw/noaction/workflows"; cw_wf noaction

    run --check-workflows cw/agree/workflows
    expect "action and workflows agree: exit 0, counted" 0 "1 setup-bazel step in the action, 2 uses of it" "$rc" "$out"

    run --check-workflows cw/direct/workflows
    expect "a workflow uses setup-bazel directly: exit 1, file named" 1 "ci.yml: uses bazel-contrib/setup-bazel directly" "$rc" "$out"

    run --check-workflows cw/nocv/workflows
    expect "the action step has no cache-version: exit 1, line" 1 "action.yml:10: no cache-version" "$rc" "$out"

    run --check-workflows cw/nohash/workflows
    expect "a cache-version without hashFiles: exit 1" 1 "action.yml:10: cache-version at line 13 has no hashFiles" "$rc" "$out"

    run --check-workflows cw/diff/workflows
    expect "a different list: exit 1" 1 "action.yml:10: cache-version at line 13 hashes" "$rc" "$out"

    run --check-workflows cw/order/workflows
    expect "a different order: exit 1" 1 "action.yml:10: cache-version at line 13 hashes" "$rc" "$out"

    run --check-workflows cw/two/workflows
    expect "two setup-bazel steps in the action: exit 1" 1 "must hold exactly one setup-bazel step, found 2" "$rc" "$out"

    run --check-workflows cw/zero/workflows
    expect "no setup-bazel step in the action: exit 1" 1 "must hold exactly one setup-bazel step, found 0" "$rc" "$out"

    # A step whose `uses:` is not on the dash line is not parsed. The
    # independent count of `uses:` lines must catch it.
    run --check-workflows cw/named/workflows
    expect "a step the parser does not read: exit 1" 1 "1 setup-bazel uses: lines but 0 parsed step(s)" "$rc" "$out"

    run --check-workflows cw/nocomposite/workflows
    expect "no workflow uses the action: exit 1, not a pass" 1 "a count of zero is not a pass" "$rc" "$out"

    run --check-workflows cw/nosaver/workflows
    expect "no job saves the caches: exit 1" 1 "exactly one job must save the caches, found 0" "$rc" "$out"

    run --check-workflows cw/twosavers/workflows
    expect "two jobs save the caches: exit 1" 1 "exactly one job must save the caches, found 2" "$rc" "$out"

    run --check-workflows cw/prsaver/workflows
    expect "the saver runs on a pull request: exit 1, file named" 1 "main.yml: the job that saves the caches must run on a push to main only" "$rc" "$out"

    run --check-workflows cw/inlineon/workflows
    expect "the events of the saver are not readable: exit 1, not a pass" 1 "must run on a push to main only" "$rc" "$out"

    run --check-workflows cw/anybranch/workflows
    expect "the saver runs on a push to each branch: exit 1" 1 "must run on a push to main only" "$rc" "$out"

    run --check-workflows cw/savernocache/workflows
    expect "the saver names no disk cache: exit 1, file named" 1 "main.yml: the job that saves the caches names no disk cache" "$rc" "$out"

    run --check-workflows cw/inlinewith/workflows
    expect "a second saver in the short form: exit 1, line shown" 1 "write each cache input on its own line" "$rc" "$out"

    run --check-workflows cw/savedefault/workflows
    expect "the action saves by default: exit 1" 1 "action.yml: the default of cache-save must be 'false'" "$rc" "$out"

    run --check-workflows cw/saveliteral/workflows
    expect "the action ignores its input cache-save: exit 1" 1 "action.yml: must pass cache-save: \${{ inputs.cache-save }}" "$rc" "$out"

    run --check-workflows cw/othername/workflows
    expect "a reader names a disk cache that no job saves: exit 1" 1 "every disk-cache name must be the same, found: d e" "$rc" "$out"

    run --check-workflows cw/exprname/workflows
    expect "a disk-cache name that is an expression: exit 1" 1 'with a literal value: cw/exprname/workflows/ci.yml:8:' "$rc" "$out"

    run --check-workflows cw/missing
    expect "a missing directory: exit 2" 2 "no directory" "$rc" "$out"

    run --check-workflows cw/noaction/workflows
    expect "a missing action file: exit 2" 2 "cannot read" "$rc" "$out"

    # A check that is skipped must not pass unseen.
    local expected_checks=35
    [ "$checks" -eq "$expected_checks" ] ||
        { echo "FAIL  checks that ran: $checks, expected $expected_checks"; fails=$((fails + 1)); }
    echo "cache_key_changed self-test: $((checks - fails)) of $checks checks passed"
    [ "$fails" -eq 0 ]
}

main() {
    if [ "${1:-}" = --self-test ]; then self_test; exit $?; fi
    if [ "${1:-}" = --check-workflows ]; then check_workflows "${2:-}"; exit $?; fi
    [ $# -ge 1 ] || { echo "usage: cache_key_changed.sh BASE_REV [--workflow FILE] | --check-workflows [DIR] | --self-test" >&2; exit 2; }
    local base="$1" wf=".github/actions/setup-bazel-cached/action.yml"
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
