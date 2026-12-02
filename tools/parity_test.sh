#!/usr/bin/env bash
# Gates tools/parity.sh's Makefile reader against facts measured on 2026-08-25.
#
# The assertions are chosen so that a broken reader cannot pass:
#   - the sorted list tools/parity-gates.txt, so a dropped, extra or duplicated gate fails
#   - a gate KNOWN to be present, so an empty read cannot pass  (positive control)
#   - a gate KNOWN to be absent, so a reader that returns everything fails
set -uo pipefail

root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$root"

# check_list MAKE_GATES_FILE LIST_FILE
# 0 = equal, 1 = differ (each differing gate named), 2 = tool failure.
# The list is a sorted file of gate names rather than a count: two branches
# that each add a different gate add two different lines and merge correctly,
# where a count merges "cleanly" to a wrong number.
check_list() {
    local mk="$1" list="$2" rc=0 g
    if [ ! -r "$list" ]; then
        echo "parity_test: TOOL FAILURE cannot read $list"
        return 2
    fi
    if ! grep -q . "$list"; then
        echo "parity_test: TOOL FAILURE $list is empty"
        return 2
    fi
    if ! LC_ALL=C sort -c "$list" 2>/dev/null; then
        echo "parity_test: FAIL $list is not sorted under LC_ALL=C"
        rc=1
    fi
    for g in $(LC_ALL=C sort "$list" | LC_ALL=C uniq -d); do
        echo "parity_test: FAIL duplicate line: $g"
        rc=1
    done
    for g in $(LC_ALL=C comm -23 <(LC_ALL=C sort -u "$mk") <(LC_ALL=C sort -u "$list")); do
        echo "parity_test: FAIL gate only in the Makefile: $g (add a line to tools/parity-gates.txt)"
        rc=1
    done
    for g in $(LC_ALL=C comm -13 <(LC_ALL=C sort -u "$mk") <(LC_ALL=C sort -u "$list")); do
        echo "parity_test: FAIL gate only in tools/parity-gates.txt: $g (remove the line)"
        rc=1
    done
    return "$rc"
}

# --- self-test (runs before anything reads the Makefile or the real list) ---
# Proves check_list can report each failure it claims to. It scrubs PATH and
# reads no machine state: every input is a fixture built in a temp dir.
if [ "${1:-}" = "--self-test" ]; then
    PATH=/usr/bin:/bin
    export PATH
    st_dir="$(mktemp -d)" || exit 2
    trap 'rm -rf "$st_dir"' EXIT
    st_fail=0
    mk() { printf '%s' "$2" > "$st_dir/$1"; }
    # expect NAME WANT_RC WANT_TEXT MAKE_FILE LIST_FILE
    expect() {
        local name="$1" want_rc="$2" want_text="$3" out rc
        out="$(check_list "$st_dir/$4" "$st_dir/$5" 2>&1)"
        rc=$?
        if [ "$rc" -ne "$want_rc" ]; then
            echo "self-test: FAIL $name: exit $rc, want $want_rc"
            st_fail=$((st_fail + 1))
        elif [ -n "$want_text" ] && ! printf '%s\n' "$out" | grep -qF "$want_text"; then
            echo "self-test: FAIL $name: output lacks '$want_text'"
            st_fail=$((st_fail + 1))
        else
            echo "self-test: ok   $name"
        fi
    }
    mk make $'aaa-probe\nbbb-probe\nccc-probe\n'
    mk good $'aaa-probe\nbbb-probe\nccc-probe\n'
    mk missing $'aaa-probe\nccc-probe\n'
    mk extra $'aaa-probe\nbbb-probe\nccc-probe\nzzz-probe\n'
    mk dup $'aaa-probe\nbbb-probe\nbbb-probe\nccc-probe\n'
    mk unsorted $'aaa-probe\nccc-probe\nbbb-probe\n'
    mk empty ''
    expect "matching list passes" 0 "" make good
    expect "gate only in Makefile" 1 "only in the Makefile: bbb-probe" make missing
    expect "gate only in list" 1 "only in tools/parity-gates.txt: zzz-probe" make extra
    expect "duplicate line" 1 "duplicate line: bbb-probe" make dup
    expect "unsorted file" 1 "not sorted" make unsorted
    expect "empty list" 2 "empty" make empty
    if [ "$st_fail" -ne 0 ]; then
        echo "parity_test --self-test: FAIL $st_fail case(s)"
        exit 1
    fi
    echo "parity_test --self-test: PASS"
    exit 0
fi

gates="$(./tools/parity.sh --list-make-gates)"
rc=$?
if [ "$rc" -ne 0 ]; then
    echo "parity_test: --list-make-gates exited $rc"
    exit 2
fi

fail=0

tmp_gates="$(mktemp)"
printf '%s\n' "$gates" > "$tmp_gates"
check_list "$tmp_gates" tools/parity-gates.txt
lrc=$?
rm -f "$tmp_gates"
if [ "$lrc" -eq 2 ]; then
    exit 2
fi
if [ "$lrc" -ne 0 ]; then
    fail=1
fi
count="$(printf '%s\n' "$gates" | grep -c .)"

# Everything below runs against a SYNTHETIC Makefile with synthetic gate names,
# written here. No real gate name appears in this test, so a gate that moves
# to Bazel and leaves the real VERIFY_ALL_DEPS cannot break it. The real
# Makefile is read only by check_list above, against tools/parity-gates.txt.
#
# The synthetic Makefile has three gates, and the middle one sits on a
# TAB-led continuation line. Make accepts a TAB as a line indent, and the
# real list has such a line: a reader that splits on spaces alone drops that
# gate without any error. `delta-probe` is DEFINED as a target but absent from
# VERIFY_ALL_DEPS, so it never runs: a reader that scrapes target definitions
# instead of the variable would wrongly include it.
tmp_make="$(mktemp)"
printf 'VERIFY_ALL_DEPS = alpha-probe \\\n\tbeta-probe \\\n\tgamma-probe\n\ndelta-probe:\n\t@true\n' > "$tmp_make"
fixture_gates="$(MAKEFILE="$tmp_make" ./tools/parity.sh --list-make-gates 2>/dev/null)"
fixture_count="$(printf '%s\n' "$fixture_gates" | grep -c .)"

# Positive controls: all three gates are read, including the TAB-led one.
if [ "$fixture_count" -ne 3 ]; then
    echo "parity_test: FAIL synthetic Makefile: read $fixture_count gates, want 3"
    fail=1
fi
for want in alpha-probe beta-probe gamma-probe; do
    if ! printf '%s\n' "$fixture_gates" | grep -qx "$want"; then
        echo "parity_test: FAIL synthetic Makefile: $want missing (a TAB-led line or an empty read)"
        fail=1
    fi
done

# Negative control.
if printf '%s\n' "$fixture_gates" | grep -qx 'delta-probe'; then
    echo "parity_test: FAIL delta-probe present (reader scraped targets, not VERIFY_ALL_DEPS)"
    fail=1
fi

# The mapping logic, exercised against an INJECTED target list. bazel is never
# invoked here: this script runs inside a Bazel sandbox and a nested query
# would contend on the output-base lock rather than returning.
tmp_targets="$(mktemp)"
printf 'alpha_probe\nbeta_probe\n' > "$tmp_targets"

# PARITY_ALLOWLIST=/dev/null keeps the real tools/parity-allowlist.txt out of
# these counts.
report="$(MAKEFILE="$tmp_make" PARITY_BAZEL_TESTS="$tmp_targets" PARITY_ALLOWLIST=/dev/null ./tools/parity.sh 2>&1)"
rc=$?
if [ "$rc" -ne 1 ]; then
    echo "parity_test: FAIL report exited $rc, expected 1 (gamma-probe is unmapped)"
    fail=1
fi

m="$(printf '%s\n' "$report" | sed -n 's/^make gates:[[:space:]]*//p')"
u="$(printf '%s\n' "$report" | sed -n 's/^unmapped:[[:space:]]*//p')"
mapped="$(printf '%s\n' "$report" | sed -n 's/^mapped:[[:space:]]*//p')"

# Exactly two gates were offered a counterpart, so exactly two must map.
if [ "$mapped" != 2 ] || [ "$m" != 3 ] || [ "$u" != 1 ]; then
    echo "parity_test: FAIL injected 2 of 3 targets: gates=$m mapped=$mapped unmapped=$u, want 3, 2, 1"
    fail=1
fi
if ! printf '%s\n' "$report" | grep -qx '  gamma-probe'; then
    echo "parity_test: FAIL the report does not name the unmapped gamma-probe"
    fail=1
fi
rm -f "$tmp_targets"

# A target list larger than one pipe buffer (64 KiB on Linux), with the two
# matching names FIRST. A match test of the form `printf "$list" | grep -q`
# stops reading at the first match; printf then dies of SIGPIPE, and under
# pipefail the found gate reads as unmapped. PR #427 grew the real list to
# 69 KB and the real report fell from about 220 mapped gates to 25. A list
# that fits in the buffer, as above, cannot show this.
tmp_targets="$(mktemp)"
{
    printf 'alpha_probe\nbeta_probe\n'
    for i in $(seq 1 4000); do printf 'zz_padding_target_number_%05d\n' "$i"; done
} > "$tmp_targets"
big="$(wc -c < "$tmp_targets")"
if [ "$big" -le 65536 ]; then
    echo "parity_test: FAIL the large target list is $big bytes, not above one pipe buffer"
    fail=1
fi
report="$(MAKEFILE="$tmp_make" PARITY_BAZEL_TESTS="$tmp_targets" PARITY_ALLOWLIST=/dev/null ./tools/parity.sh 2>&1)"
mapped="$(printf '%s\n' "$report" | sed -n 's/^mapped:[[:space:]]*//p')"
if [ "$mapped" != 2 ]; then
    echo "parity_test: FAIL a $big-byte target list mapped $mapped of the 2 offered gates (a match test lost to SIGPIPE)"
    fail=1
fi
rm -f "$tmp_targets"

# An allowlisted gate must leave the unmapped count, and an entry with no
# reason must be refused rather than silently accepted.
tmp_allow="$(mktemp)"
tmp_empty="$(mktemp)"
: > "$tmp_empty"   # no Bazel targets at all, so only the allowlist can move it

echo "gamma-probe covered elsewhere, see spec 4.7" > "$tmp_allow"
base_u="$(MAKEFILE="$tmp_make" PARITY_BAZEL_TESTS="$tmp_empty" PARITY_ALLOWLIST=/dev/null ./tools/parity.sh 2>/dev/null | sed -n 's/^unmapped:[[:space:]]*//p')"
allow_u="$(MAKEFILE="$tmp_make" PARITY_BAZEL_TESTS="$tmp_empty" PARITY_ALLOWLIST="$tmp_allow" ./tools/parity.sh 2>/dev/null | sed -n 's/^unmapped:[[:space:]]*//p')"
if [ "$base_u" != 3 ] || [ "$((base_u - allow_u))" -ne 1 ]; then
    echo "parity_test: FAIL allowlisting one gate moved unmapped $base_u -> $allow_u (want 3 -> 2)"
    fail=1
fi

echo "gamma-probe" > "$tmp_allow"
MAKEFILE="$tmp_make" PARITY_BAZEL_TESTS="$tmp_empty" PARITY_ALLOWLIST="$tmp_allow" ./tools/parity.sh >/dev/null 2>&1
if [ $? -ne 2 ]; then
    echo "parity_test: FAIL an allowlist entry with no reason was accepted"
    fail=1
fi
rm -f "$tmp_allow" "$tmp_empty" "$tmp_make"

if [ "$fail" -eq 0 ]; then
    echo "parity_test: PASS $count gates match tools/parity-gates.txt, mapping, arithmetic and allowlist correct"
fi
exit "$fail"
