#!/usr/bin/env bash
# check_control_patches.sh: every red-control patch must still apply.
#
# Usage: tools/check_control_patches.sh
#        tools/check_control_patches.sh --self-test
#
# Each gate in tools/families.tsv has a red control under tools/teeth/.
# tools/family_parity.sh proves that a control turns its own target red, but
# that takes long, and on 2026-12-07 CI ran it for some families only: the
# control patch of one family stopped applying after a change to another
# family, and no check saw it. This script needs no Bazel and no build. It runs
# `git apply --check` on the plain tree for:
#   - every .patch or .diff file under tools/teeth/, and
#   - every red_control path in tools/families.tsv that ends in .patch or .diff.
# (family_parity.sh treats .patch and .diff files alike.)
#
# It fails (exit 1) when
#   - a patch does not apply (the message names the patch),
#   - families.tsv names a patch file that does not exist,
#   - it finds zero patches: a check that reads nothing must not pass.
# Exit 2: the script itself failed (usage, no repository, no git).
#
# Environment: CCP_ROOT overrides the repository root (the self-test uses it).
set -uo pipefail

# The pre-push hook exports GIT_DIR. It would point git at the wrong repository.
unset GIT_DIR GIT_WORK_TREE

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
SELF="$HERE/$(basename "${BASH_SOURCE[0]}")"

# check_root <root>: prints a line for each failure, returns 0 or 1.
check_root() {
    local root="$1" tsv p rc=0 n=0 failed=0
    tsv="$root/tools/families.tsv"
    if [ ! -f "$tsv" ]; then
        echo "check_control_patches: FAIL: $tsv does not exist" >&2
        return 1
    fi

    # The two sources go in one sorted list, one path for each line, relative
    # to the root. A patch named by both sources is checked once.
    local -a patches=()
    local line
    while IFS= read -r line; do
        [ -n "$line" ] && patches+=("$line")
    done < <(
        {
            if [ -d "$root/tools/teeth" ]; then
                (cd "$root" && find tools/teeth -type f \( -name '*.patch' -o -name '*.diff' \))
            fi
            awk -F'\t' 'NR > 1 && $4 ~ /\.(patch|diff)$/ {print $4}' "$tsv"
        } | LC_ALL=C sort -u
    )

    if [ "${#patches[@]}" -eq 0 ]; then
        echo "check_control_patches: FAIL: found zero control patches (tools/teeth and $tsv)" >&2
        return 1
    fi

    for p in "${patches[@]}"; do
        n=$((n + 1))
        if [ ! -f "$root/$p" ]; then
            echo "check_control_patches: FAIL: $p is named but does not exist" >&2
            failed=$((failed + 1))
            continue
        fi
        local err
        err="$(git -C "$root" apply --check -- "$root/$p" 2>&1)"
        rc=$?
        if [ "$rc" -ne 0 ]; then
            echo "check_control_patches: FAIL: $p does not apply" >&2
            printf '%s\n' "$err" | sed 's/^/    /' >&2
            failed=$((failed + 1))
        fi
    done

    if [ "$failed" -ne 0 ]; then
        echo "check_control_patches: FAIL: $failed of $n control patches are broken" >&2
        return 1
    fi
    echo "check_control_patches: PASS: $n control patches apply"
    return 0
}

# ---------------------------------------------------------------------------
# --self-test: a scratch git repository with a good and a bad patch.
# ---------------------------------------------------------------------------
self_test() {
    local rc=0 out status
    S="$(mktemp -d)"  # global: the EXIT trap runs after this function returns
    trap 'rm -rf "$S"' EXIT
    echo "=== check_control_patches --self-test ==="

    git -C "$S" init -q . || { echo "self-test: git init failed" >&2; return 2; }
    git -C "$S" config user.email t@example.invalid
    git -C "$S" config user.name t
    git -C "$S" config commit.gpgsign false
    mkdir -p "$S/tools/teeth/fam"
    printf 'one\ntwo\nthree\n' >"$S/a.txt"
    printf 'gate\tfamily\tbazel_target\tred_control\n' >"$S/tools/families.tsv"
    git -C "$S" add -A
    git -C "$S" commit -q -m base || { echo "self-test: commit failed" >&2; return 2; }

    # good.patch changes line two. bad.patch expects a line that is not there.
    printf 'one\nTWO\nthree\n' >"$S/a.txt"
    git -C "$S" diff >"$S/good.patch"
    git -C "$S" checkout -q -- a.txt
    sed 's/^ one$/ nothere/' "$S/good.patch" >"$S/bad.patch"

    expect() {  # $1 label, $2 expected status (0 or 1), $3 pattern the output must hold
        out="$(CCP_ROOT="$S" bash "$SELF" 2>&1)"
        status=$?
        # A here-string, not a pipe: under pipefail, `printf | grep -q` can
        # lose a match when grep exits before printf finishes (#436).
        if [ "$status" -eq "$2" ] && grep -q -- "$3" <<<"$out"; then
            echo "ok: $1 (exit $status)"
        else
            echo "NOT OK: $1 (exit $status, wanted $2, pattern '$3')"
            printf '%s\n' "$out" | sed 's/^/    /'
            rc=1
        fi
    }

    # Case 1: one patch that applies gives a pass.
    cp "$S/good.patch" "$S/tools/teeth/fam/good.patch"
    expect "a patch that applies passes" 0 "PASS: 1 control patches"

    # Case 2: add a patch that does not apply. The failure names it.
    cp "$S/bad.patch" "$S/tools/teeth/fam/bad.patch"
    expect "a patch that does not apply fails and is named" 1 "tools/teeth/fam/bad.patch does not apply"

    # Case 3: families.tsv names a patch that does not exist.
    rm "$S/tools/teeth/fam/bad.patch"
    printf 'g1\tfam\t//t:g1\ttools/teeth/fam/missing.patch\n' >>"$S/tools/families.tsv"
    expect "a named patch that does not exist fails" 1 "missing.patch is named but does not exist"

    # Case 4: a bad patch named only in families.tsv, outside tools/teeth.
    sed -i '$d' "$S/tools/families.tsv"
    cp "$S/bad.patch" "$S/elsewhere.patch"
    printf 'g1\tfam\t//t:g1\telsewhere.patch\n' >>"$S/tools/families.tsv"
    expect "a bad patch named in families.tsv fails" 1 "elsewhere.patch does not apply"

    # Case 5: an empty patch directory and no named patch gives a failure.
    sed -i '$d' "$S/tools/families.tsv"
    rm "$S/tools/teeth/fam/good.patch"
    expect "zero patches fails" 1 "found zero control patches"

    # Case 6: no tools/teeth directory at all also gives a failure.
    rm -rf "$S/tools/teeth"
    expect "no teeth directory fails" 1 "found zero control patches"

    if [ "$rc" -eq 0 ]; then
        echo "check_control_patches --self-test: TEETH CONFIRMED"
    else
        echo "check_control_patches --self-test: TEETH MISSING"
    fi
    return "$rc"
}

case "${1:-}" in
    --self-test)
        self_test
        exit $?
        ;;
    "")
        check_root "${CCP_ROOT:-$(cd "$HERE/.." && pwd)}"
        exit $?
        ;;
    *)
        echo "usage: check_control_patches.sh | --self-test" >&2
        exit 2
        ;;
esac
