#!/usr/bin/env bash
# Proof that the disk cache hits across worktrees (spec 6.4, plan Task 10).
#
# Usage:
#   tools/cache_hit_proof.sh [--self-test]
#   tools/cache_hit_proof.sh [--concurrent] [--edit FILE]
#
# Default: creates two scratch worktrees of HEAD under $TMPDIR, runs
# `tools/bazel_local.sh test //... --build_event_json_file=<f>` in the first and
# then in the second. Every testResult of the second run must be a cache hit
# (cachedLocally, or executionInfo.cachedRemotely, which is how Bazel reports a
# disk-cache hit). Each miss is printed with its target. Exit 0 = all hit,
# 1 = at least one miss or a failed run, 2 = the proof could not run (a tool
# failed, or the second run holds zero test results).
#
# --concurrent  Review Focus 5. Start both runs at once. Both must exit 0 and
#               list the same test labels with the same status. No hit rate is
#               required. Use it with PROOF_DISK_CACHE on an empty directory.
# --edit FILE   Append a comment line to FILE in the SECOND worktree only,
#               before its run (spec 6.6: a comment-only edit). The tool then
#               reports how many tests re-ran. This is a measurement and not a
#               gate: the exit status stays 0 when only misses are found.
#
# Environment:
#   PROOF_DISK_CACHE  --disk_cache override (a scratch path). Default: the
#                     shared cache that --config=local names.
#   PROOF_KEEP=1      Keep the worktrees and output bases (debugging only).
#   PROOF_EXTRA       Extra words for the bazel_local.sh test command.
#
# The worktrees and their output bases are removed on exit, on failure too.
# Bazel servers are stopped with `bazel shutdown` inside the worktree that
# started them. Nothing is killed by a pattern.
set -uo pipefail

# The pre-push hook exports GIT_DIR; a worktree command would then act on the
# wrong repository.
unset GIT_DIR GIT_WORK_TREE GIT_INDEX_FILE

here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
root="$(cd "$here/.." && pwd)"

# classify <bep-json-file>: one line per testResult, "label<TAB>hit|miss<TAB>status".
classify() {
    jq -r 'select(.id.testResult != null)
           | [ .id.testResult.label,
               (if (.testResult.cachedLocally // false)
                   or (.testResult.executionInfo.cachedRemotely // false)
                then "hit" else "miss" end),
               (.testResult.status // "UNKNOWN") ] | @tsv' "$1"
}

# check_hits <bep-json-file>: prints misses; 0 all hit, 1 a miss, 2 no results.
check_hits() {
    local rows total misses
    rows="$(classify "$1")" || { echo "cache_hit_proof: jq failed on $1" >&2; return 2; }
    [ -n "$rows" ] || { echo "cache_hit_proof: no test results in $1" >&2; return 2; }
    total="$(printf '%s\n' "$rows" | grep -c .)"
    misses="$(printf '%s\n' "$rows" | awk -F'\t' '$2 == "miss" { print $1 }')"
    if [ -n "$misses" ]; then
        echo "cache_hit_proof: MISS ($(printf '%s\n' "$misses" | grep -c .) of $total):" >&2
        printf '%s\n' "$misses" | sed 's/^/  /' >&2
        return 1
    fi
    echo "cache_hit_proof: all $total test results were cache hits"
    return 0
}

# The analyser lane targets (tag "analysis") need cppcheck and a pinned gcc. A
# machine without them stops them with "tool identity" (tools/bazel_local.sh
# prints a note), and that failure says nothing about the disk cache.
proof_tag_flags() {
    echo "--build_tag_filters=-analysis --test_tag_filters=-analysis"
}

self_test() {
    local rc
    d="$(mktemp -d)" || exit 2 # global: the EXIT trap reads it
    trap 'rm -rf "$d"' EXIT
    ev() { # label cachedLocally cachedRemotely
        printf '{"id":{"testResult":{"label":"%s","run":1}},"testResult":{"status":"PASSED","cachedLocally":%s,"executionInfo":{"cachedRemotely":%s}}}\n' "$1" "$2" "$3"
    }
    { ev //a:t1 true false; ev //a:t2 false true; echo '{"id":{"started":{}}}'; } >"$d/ok.json"
    { ev //a:t1 true false; ev //b:slow false false; } >"$d/miss.json"
    echo '{"id":{"started":{}}}' >"$d/none.json"

    check_hits "$d/ok.json" >/dev/null 2>&1; rc=$?
    [ "$rc" = 0 ] || { echo "self-test FAIL: all cached gave $rc, want 0" >&2; exit 1; }
    out="$(check_hits "$d/miss.json" 2>&1)"; rc=$?
    [ "$rc" = 1 ] || { echo "self-test FAIL: one miss gave $rc, want 1" >&2; exit 1; }
    case "$out" in *"//b:slow"*) ;; *) echo "self-test FAIL: miss not named: $out" >&2; exit 1 ;; esac
    case "$out" in *"//a:t1"*) echo "self-test FAIL: a hit was named as a miss" >&2; exit 1 ;; esac
    check_hits "$d/none.json" >/dev/null 2>&1; rc=$?
    [ "$rc" = 2 ] || { echo "self-test FAIL: zero results gave $rc, want 2" >&2; exit 1; }
    # The proof runs `test //...` on a machine that may have no cppcheck, so it
    # must skip the analyser lane targets (tag "analysis"), which stop with
    # "tool identity" there. The flags must reach both filters.
    flags="$(proof_tag_flags 2>/dev/null)" || { echo "self-test FAIL: proof_tag_flags is not defined" >&2; exit 1; }
    case "$flags" in *--build_tag_filters=-analysis*) ;; *) echo "self-test FAIL: no build tag filter in: $flags" >&2; exit 1 ;; esac
    case "$flags" in *--test_tag_filters=-analysis*) ;; *) echo "self-test FAIL: no test tag filter in: $flags" >&2; exit 1 ;; esac
    echo "cache_hit_proof self-test: PASS"
}

mode=hits
edit=""
while [ "$#" -gt 0 ]; do
    case "$1" in
        --self-test) self_test; exit $? ;;
        --concurrent) mode=concurrent ;;
        --edit) shift; edit="${1:-}"; [ -n "$edit" ] || { echo "--edit needs a file" >&2; exit 2; } ;;
        *) echo "usage: cache_hit_proof.sh [--self-test] [--concurrent] [--edit FILE]" >&2; exit 2 ;;
    esac
    shift
done

command -v jq >/dev/null 2>&1 || { echo "cache_hit_proof: jq not found" >&2; exit 2; }

scratch="$(mktemp -d "${TMPDIR:-/tmp}/cache_hit_proof.XXXXXX")" || exit 2
wt1="$scratch/wt1"
wt2="$scratch/wt2"
made=()

cleanup() {
    local w
    if [ "${PROOF_KEEP:-0}" = 1 ]; then
        echo "cache_hit_proof: kept $scratch" >&2
        return
    fi
    for w in "${made[@]}"; do
        # expunge removes the output base and stops the server of this worktree.
        (cd "$w" && bazel clean --expunge >/dev/null 2>&1)
        (cd "$w" && bazel shutdown >/dev/null 2>&1)
        git -C "$root" worktree remove --force "$w" >/dev/null 2>&1
    done
    rm -rf "$scratch"
    git -C "$root" worktree prune >/dev/null 2>&1
}
trap cleanup EXIT

for w in "$wt1" "$wt2"; do
    git -C "$root" worktree add --detach "$w" HEAD >/dev/null 2>&1 \
        || { echo "cache_hit_proof: git worktree add failed for $w" >&2; exit 2; }
    made+=("$w")
done

if [ -n "$edit" ]; then
    printf '\n/* cache_hit_proof: comment-only edit */\n' >>"$wt2/$edit" \
        || { echo "cache_hit_proof: cannot edit $edit" >&2; exit 2; }
fi

cache_flags=()
[ -n "${PROOF_DISK_CACHE:-}" ] && cache_flags=("--disk_cache=$PROOF_DISK_CACHE")
# shellcheck disable=SC2206
extra=($(proof_tag_flags) ${PROOF_EXTRA:-})

run_in() { # worktree bep-file
    (cd "$1" && tools/bazel_local.sh test //... "--build_event_json_file=$2" \
        "${cache_flags[@]}" "${extra[@]}" >"$2.log" 2>&1)
}

echo "cache_hit_proof: uptime: $(uptime)"

if [ "$mode" = concurrent ]; then
    run_in "$wt1" "$scratch/b1.json" & p1=$!
    run_in "$wt2" "$scratch/b2.json" & p2=$!
    wait "$p1"; rc1=$?
    wait "$p2"; rc2=$?
    echo "cache_hit_proof: concurrent exit statuses: $rc1 $rc2"
    [ "$rc1" = 0 ] && [ "$rc2" = 0 ] || { tail -20 "$scratch/b1.json.log" "$scratch/b2.json.log" >&2; exit 1; }
    classify "$scratch/b1.json" | awk -F'\t' '{print $1 "\t" $3}' | sort >"$scratch/v1"
    classify "$scratch/b2.json" | awk -F'\t' '{print $1 "\t" $3}' | sort >"$scratch/v2"
    [ -s "$scratch/v1" ] || { echo "cache_hit_proof: no test results" >&2; exit 2; }
    if cmp -s "$scratch/v1" "$scratch/v2"; then
        echo "cache_hit_proof: equal verdicts ($(wc -l <"$scratch/v1") tests)"
        exit 0
    fi
    diff "$scratch/v1" "$scratch/v2" >&2
    exit 1
fi

run_in "$wt1" "$scratch/b1.json"; rc1=$?
echo "cache_hit_proof: first run exit $rc1"
[ "$rc1" = 0 ] || { tail -30 "$scratch/b1.json.log" >&2; echo "cache_hit_proof: first run failed" >&2; exit 1; }
echo "cache_hit_proof: uptime: $(uptime)"
run_in "$wt2" "$scratch/b2.json"; rc2=$?
echo "cache_hit_proof: second run exit $rc2"
[ "$rc2" = 0 ] || { tail -30 "$scratch/b2.json.log" >&2; echo "cache_hit_proof: second run failed" >&2; exit 1; }

check_hits "$scratch/b2.json"; rc=$?
if [ -n "$edit" ]; then
    n_total="$(classify "$scratch/b2.json" | grep -c .)"
    n_miss="$(classify "$scratch/b2.json" | awk -F'\t' '$2=="miss"' | grep -c .)"
    echo "cache_hit_proof: edit of $edit: $n_miss of $n_total tests re-ran, $((n_total - n_miss)) stayed cached"
    [ "$rc" = 2 ] && exit 2
    exit 0
fi
exit "$rc"
