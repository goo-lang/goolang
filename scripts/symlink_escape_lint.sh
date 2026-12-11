#!/usr/bin/env bash
# symlink-escape-lint: a script that a Bazel test runs must not resolve a
# symlink back into the real tree.  (spec 6.4, invariant I2)
#
# WHY. Bazel's default sandbox presents each declared input as a symlink into
# the real workspace.  `realpath`, `readlink -f`, `pwd -P` and
# `git rev-parse --show-toplevel` follow that symlink OUT of the sandbox, where
# every file exists whether the target declared it or not.  A test that reads
# an undeclared file this way passes today and goes stale when the file
# changes.  A cached PASS then means less than an uncached run (spec
# anti-goal 1).
#
# WHAT IT CHECKS. For every `.sh` file that a Bazel test runs (the source
# files in `deps(tests(//...))`), each non-comment line that matches one of
# the four patterns is a hit, unless the line carries `# escape-ok: <reason>`.
# A waiver with no reason is a hit.
#
# RATCHET. scripts/symlink-escape-baseline.txt holds the hit count of each
# file today (`<path><TAB><count>`).  A count may fall, never rise.  A file
# that is not in the baseline has an allowed count of 0.  When a count falls,
# the gate passes and prints a note to lower the baseline.
#
# KNOWN LIMIT. `cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd` is NOT checked.
# Bash resolves BASH_SOURCE to the sandbox symlink path, and a logical `pwd`
# stays inside the sandbox, so the form is only harmful when a later line reads
# a file that is outside the runfiles.  A line-level check cannot see that.
# `--count-own-location` prints how many files use the form, for information.
#
# Usage: symlink_escape_lint.sh [--self-test | --write-baseline | --count-own-location]
# Environment:
#   LINT_FILES     a file that lists the scripts to check, one path for each
#                  line.  It replaces the Bazel query (the hermetic test uses it).
#   LINT_BASELINE  the baseline file (default: scripts/symlink-escape-baseline.txt).
#   BAZEL          the bazel command (default: bazel).
# Exit: 0 pass, 1 a count rose, 2 the tool could not run.
set -u

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
SELF="${BASH_SOURCE[0]}"
PATTERN='realpath|readlink -f|pwd -P|git rev-parse'  # escape-ok: pattern or fixture text, not a path lookup

# hits FILE: print "<line number>: <line>" for each unwaived match.
hits() {
    awk -v pat="$PATTERN" '
        /^[[:space:]]*#/ { next }
        $0 !~ pat { next }
        /# escape-ok:[ \t]*[^ \t]/ { next }
        { print FNR ": " $0 }
    ' "$1"
}

# list_files: the scripts that a Bazel test runs, one path for each line,
# relative to the repository root.
list_files() {
    if [ -n "${LINT_FILES:-}" ]; then
        if [ ! -r "$LINT_FILES" ]; then
            echo "symlink-escape-lint: cannot read LINT_FILES=$LINT_FILES" >&2
            return 2
        fi
        cat "$LINT_FILES"
        return 0
    fi
    local bz="${BAZEL:-bazel}" out
    if ! command -v "$bz" >/dev/null 2>&1; then
        echo "symlink-escape-lint: FAIL: '$bz' not found; a missing tool fails the gate" >&2
        return 2
    fi
    out="$(cd "$ROOT" && "$bz" query 'kind("source file", deps(tests(//...)))' --output=label 2>/dev/null)" || {
        echo "symlink-escape-lint: bazel query failed" >&2
        return 2
    }
    # //pkg:name.sh -> pkg/name.sh ; //:name.sh -> name.sh ; external (@) skipped.
    printf '%s\n' "$out" | grep -E '^//.*\.sh$' | sed -e 's|^//||' -e 's|^:||' -e 's|:|/|' | LC_ALL=C sort -u
}

# resolve PATH: an absolute path stays, a relative one is under the repository.
resolve() {
    case "$1" in /*) printf '%s\n' "$1" ;; *) printf '%s\n' "$ROOT/$1" ;; esac
}

# counts: print "<path><TAB><count>" for each file with at least one hit.
# Returns 2 when the list is empty or a file is unreadable.
counts() {
    local files f n p
    files="$(list_files)" || return 2
    if [ -z "$files" ]; then
        echo "symlink-escape-lint: FAIL: the file list is empty, so nothing was checked" >&2
        return 2
    fi
    while IFS= read -r f; do
        [ -n "$f" ] || continue
        p="$(resolve "$f")"
        if [ ! -r "$p" ]; then
            echo "symlink-escape-lint: FAIL: cannot read $f" >&2
            return 2
        fi
        n="$(hits "$p" | grep -c .)"
        [ "$n" -gt 0 ] && printf '%s\t%s\n' "$f" "$n"
    done <<< "$files"
    return 0
}

run_lint() {
    local base="${LINT_BASELINE:-$ROOT/scripts/symlink-escape-baseline.txt}"
    if [ ! -r "$base" ]; then
        echo "symlink-escape-lint: FAIL: cannot read baseline $base" >&2
        return 2
    fi
    local cur rc
    cur="$(counts)"; rc=$?
    [ "$rc" -eq 0 ] || return 2

    local failed=0 lowered=0 f n allowed p
    if [ -n "$cur" ]; then
        while IFS=$'\t' read -r f n; do
            allowed="$(awk -F'\t' -v f="$f" '$0 !~ /^#/ && $1 == f { print $2 }' "$base")"
            allowed="${allowed:-0}"
            if [ "$n" -gt "$allowed" ]; then
                echo "symlink-escape-lint: FAIL: $f has $n escape(s), baseline allows $allowed" >&2
                p="$(resolve "$f")"
                hits "$p" | sed 's/^/    /' >&2
                failed=1
            elif [ "$n" -lt "$allowed" ]; then
                echo "symlink-escape-lint: note: $f fell from $allowed to $n; lower the baseline"
                lowered=1
            fi
        done <<< "$cur"
    fi
    # A baseline file that now has zero hits is a fall too.
    while IFS=$'\t' read -r f allowed; do
        case "$f" in ''|'#'*) continue ;; esac
        if ! printf '%s\n' "$cur" | awk -F'\t' -v f="$f" '$1 == f { found = 1 } END { exit !found }'; then
            if list_files | grep -qxF "$f"; then
                echo "symlink-escape-lint: note: $f fell from $allowed to 0; lower the baseline"
                lowered=1
            fi
        fi
    done < "$base"

    if [ "$failed" -ne 0 ]; then
        echo "symlink-escape-lint: FAIL: a count rose above the baseline. Remove the escape, or add '# escape-ok: <reason>'." >&2
        return 1
    fi
    [ "$lowered" -eq 1 ] && echo "symlink-escape-lint: PASS (baseline can be lowered)" && return 0
    echo "symlink-escape-lint: PASS"
}

write_baseline() {
    local cur rc
    cur="$(counts)"; rc=$?
    [ "$rc" -eq 0 ] || return 2
    printf '# symlink-escape-lint baseline: <path><TAB><count>. A count may fall, never rise.\n'
    printf '# Regenerate under LC_ALL=C: LC_ALL=C scripts/symlink_escape_lint.sh --write-baseline\n'
    printf '%s\n' "$cur" | LC_ALL=C sort
}

count_own_location() {
    local files f p n total=0 used=0
    files="$(list_files)" || return 2
    while IFS= read -r f; do
        [ -n "$f" ] || continue
        p="$(resolve "$f")"
        n="$(grep -cE 'cd +"?\$\(dirname +"?\$\{?(BASH_SOURCE\[0\]|0)\}?"?\)' "$p")"
        total=$((total + n))
        [ "$n" -gt 0 ] && used=$((used + 1))
    done <<< "$files"
    echo "own-location form: $total line(s) in $used file(s) (not gated)"
}

self_test() {
    # No machine state: a fixed PATH, fixture files in a scratch directory.
    local PATH=/usr/bin:/bin
    export PATH
    unset BAZEL LINT_FILES LINT_BASELINE
    local tmp; tmp="$(mktemp -d)" || return 2
    trap 'rm -rf "$tmp"' RETURN
    local fails=0 rc out

    # check NAME EXPECTED_RC [EXPECTED_TEXT]: reads $rc and $out of the last run.
    check() {
        if [ "$rc" -ne "$2" ]; then
            echo "self-test FAIL: $1: exit $rc, wanted $2"; echo "$out" | sed 's/^/    /'
            fails=$((fails + 1)); return
        fi
        if [ -n "${3:-}" ] && ! printf '%s' "$out" | grep -qF -- "$3"; then
            echo "self-test FAIL: $1: output lacks '$3'"; echo "$out" | sed 's/^/    /'
            fails=$((fails + 1)); return
        fi
        echo "self-test ok: $1"
    }
    # run LIST BASELINE: run the lint on fixtures.
    run() {
        out="$(LINT_FILES="$1" LINT_BASELINE="$2" bash "$SELF" 2>&1)"; rc=$?
    }
    mkf() { printf '%s\n' "$2" > "$tmp/$1"; }
    list() { local l="$tmp/list.$1"; shift; : > "$l"; for x in "$@"; do echo "$tmp/$x" >> "$l"; done; echo "$l"; }

    : > "$tmp/base.empty"; echo '# fixture' > "$tmp/base.empty"

    # 1. realpath is reported.
    mkf bad.sh 'x="$(realpath "$0")"'  # escape-ok: pattern or fixture text, not a path lookup
    run "$(list a bad.sh)" "$tmp/base.empty"
    check "realpath is reported" 1 "bad.sh has 1 escape"  # escape-ok: pattern or fixture text, not a path lookup

    # 2. every pattern is reported.
    printf '%s\n' 'a=$(readlink -f x)' 'cd . && pwd -P' 'r=$(git rev-parse --show-toplevel)' > "$tmp/all.sh"  # escape-ok: pattern or fixture text, not a path lookup
    run "$(list b all.sh)" "$tmp/base.empty"
    check "all four patterns are reported" 1 "has 3 escape"

    # 3. a waiver with a reason is not reported.
    mkf ok.sh 'x="$(realpath "$0")"  # escape-ok: reads a file declared in data'
    run "$(list c ok.sh)" "$tmp/base.empty"
    check "waiver with reason passes" 0 "PASS"

    # 4. a waiver with no reason is reported.
    mkf noreason.sh 'x="$(realpath "$0")"  # escape-ok:'
    run "$(list d noreason.sh)" "$tmp/base.empty"
    check "waiver without reason is reported" 1 "noreason.sh has 1 escape"
    mkf spaces.sh 'x="$(realpath "$0")"  # escape-ok:    '
    run "$(list d2 spaces.sh)" "$tmp/base.empty"
    check "waiver with blank reason is reported" 1 "spaces.sh has 1 escape"

    # 5. a comment line is not reported.
    mkf comment.sh '  # realpath here is only prose'  # escape-ok: pattern or fixture text, not a path lookup
    run "$(list e comment.sh)" "$tmp/base.empty"
    check "comment line passes" 0 "PASS"

    # 6. an empty file list is exit 2.
    : > "$tmp/list.empty"
    run "$tmp/list.empty" "$tmp/base.empty"
    check "empty list is exit 2" 2 "empty"

    # 7. a missing file in the list is exit 2.
    run "$(list f nosuch.sh)" "$tmp/base.empty"
    check "missing file is exit 2" 2 "cannot read"

    # 8. a missing bazel fails the gate; it does not skip.
    out="$(env -u LINT_FILES LINT_BASELINE="$tmp/base.empty" BAZEL=/nonexistent/bazel bash "$SELF" 2>&1)"; rc=$?
    check "missing bazel is exit 2" 2 "not found"

    # Ratchet. Baseline: bad.sh allows 2.
    printf '# fixture\n%s\t2\n' "$tmp/bad2.sh" > "$tmp/base.two"
    printf '%s\n' 'a=$(realpath x)' 'b=$(realpath y)' > "$tmp/bad2.sh"  # escape-ok: pattern or fixture text, not a path lookup
    run "$(list g bad2.sh)" "$tmp/base.two"
    check "count equal to baseline passes" 0 "PASS"

    printf '%s\n' 'a=$(realpath x)' 'b=$(realpath y)' 'c=$(realpath z)' > "$tmp/bad2.sh"  # escape-ok: pattern or fixture text, not a path lookup
    run "$(list g bad2.sh)" "$tmp/base.two"
    check "count above baseline fails" 1 "has 3 escape(s), baseline allows 2"

    printf '%s\n' 'a=$(realpath x)' > "$tmp/bad2.sh"  # escape-ok: pattern or fixture text, not a path lookup
    run "$(list g bad2.sh)" "$tmp/base.two"
    check "count below baseline passes with a note" 0 "lower the baseline"

    printf '%s\n' 'a=1' > "$tmp/bad2.sh"
    run "$(list g bad2.sh)" "$tmp/base.two"
    check "count at zero passes with a note" 0 "fell from 2 to 0"

    # A file missing from the baseline with one hit fails.
    mkf new.sh 'p=$(pwd -P)'  # escape-ok: pattern or fixture text, not a path lookup
    run "$(list h new.sh)" "$tmp/base.two"
    check "unlisted file with one hit fails" 1 "baseline allows 0"

    # A missing baseline is exit 2.
    run "$(list h new.sh)" "$tmp/nobase"
    check "missing baseline is exit 2" 2 "cannot read baseline"

    # --write-baseline output feeds the ratchet back to PASS.
    printf '%s\n' 'a=$(realpath x)' 'b=$(realpath y)' > "$tmp/bad2.sh"  # escape-ok: pattern or fixture text, not a path lookup
    LINT_FILES="$(list i bad2.sh clean.sh)"
    mkf clean.sh 'echo hi'
    out="$(LINT_FILES="$LINT_FILES" bash "$SELF" --write-baseline 2>&1)"; rc=$?
    check "write-baseline runs" 0 "bad2.sh	2"
    printf '%s\n' "$out" > "$tmp/base.gen"
    run "$LINT_FILES" "$tmp/base.gen"
    check "generated baseline passes" 0 "PASS"

    if [ "$fails" -ne 0 ]; then
        echo "symlink-escape-lint --self-test: FAIL ($fails)"; return 1
    fi
    echo "symlink-escape-lint --self-test: PASS"
}

case "${1:-}" in
    --self-test) self_test; exit $? ;;
    --write-baseline) write_baseline; exit $? ;;
    --count-own-location) count_own_location; exit $? ;;
    '') run_lint; exit $? ;;
    *) echo "usage: symlink_escape_lint.sh [--self-test | --write-baseline | --count-own-location]" >&2; exit 2 ;;
esac
