#!/usr/bin/env bash
# lane_count_test.sh -- Task 4 Step 2 of the Bazel verify-core stage 2 plan.
#
# `bazel build //tools/analysis:all_sarif` must give ONE output per C source
# file in each per-file lane (gcc -fanalyzer, clang-tidy) and ONE
# cppcheck.sarif. The expected count does not come from the aspect that makes
# the outputs: it comes from `bazel query` over the two targets, so an aspect
# that skips a file cannot also lower the number it is compared with.
#
# The query counts every .c file under //src in the transitive closure of
# //src/compiler:goo and //src/runtime:goo_runtime_archive. That is the
# generated parser (//src/parser/gen:parser.tab.c) plus every source file, and
# no file of an external repository (NNG, LLVM).
#
# Each source file must also appear BY NAME in both lanes, under the key that
# scripts/analyzer_lanes_probe.sh uses ("/" -> "__"). A generated file has no
# source path, so its key is its Make path from GENERATED_MAKE_PATHS in
# tools/analysis.bzl (src/parser/parser.tab.c -> src__parser__parser.tab.c).
# Without that key, a missing parser output would pass whenever another file
# filled the count.
#
# THE GATE. `make lane-count-probe` runs this test (and --self-test first) in
# verify-core, and the Bazel CI job runs both as a step, on each pull request.
# It cannot be a sandboxed sh_test: it runs `bazel query` and `bazel build`,
# which contend on the output-base lock inside a Bazel sandbox (the same
# reason as tools/verify_core_split_probe.sh, tools/parity-allowlist.txt).
#
# --self-test feeds the comparison synthetic lane listings: a complete set
# passes, and each defect (a missing output of either lane, a missing parser
# output with the count held, a surplus output, no cppcheck.sarif, two of them)
# fails and names the file. It runs no Bazel and reads no machine state.
#
# Usage: tools/analysis/lane_count_test.sh [--self-test]
#   BAZEL_FLAGS  extra flags for build and cquery (CI: --config=ci)
#   BAZEL  the Bazel command (default: tools/bazel_local.sh, the wrapper that
#          make uses, so the host fingerprint is in every action key)
#
# Exit 0 when every check holds, 1 when one does not, 2 when Bazel fails.
set -uo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
cd "$ROOT" || exit 2
NAME="lane-count-test"

# compare <want> <want_keys> <got_gcc> <got_clang-tidy> <cppcheck count>
# The verdict of the three comparisons. Prints a line for each defect and for
# each lane that holds. Returns 1 on any defect.
compare() {
    local want="$1" want_keys="$2" cpp="$5" lane got_file got missing extra fail=0
    for lane in gcc clang-tidy; do
        if [ "$lane" = gcc ]; then got_file="$3"; else got_file="$4"; fi
        got="$(wc -l <"$got_file")"
        missing="$(LC_ALL=C comm -23 "$want_keys" "$got_file")"
        extra="$(LC_ALL=C comm -13 "$want_keys" "$got_file")"
        if [ "$got" -ne "$want" ]; then
            echo "$NAME: FAIL ($lane lane: $got outputs, bazel query counts $want source files)"
            fail=1
        fi
        if [ -n "$missing" ]; then
            echo "$NAME: FAIL ($lane lane: no output for these source files)"
            printf '    %s\n' $missing
            fail=1
        fi
        if [ -n "$extra" ]; then
            echo "$NAME: FAIL ($lane lane: outputs for no source file of the two targets)"
            printf '    %s\n' $extra
            fail=1
        fi
        if [ -z "$missing" ] && [ -z "$extra" ] && [ "$got" -eq "$want" ]; then
            echo "    ok: $lane lane has $got outputs for $want source files"
        fi
    done
    if [ "$cpp" -ne 1 ]; then
        echo "$NAME: FAIL ($cpp cppcheck.sarif outputs, want exactly 1)"
        fail=1
    else
        echo "    ok: one cppcheck.sarif"
    fi
    return "$fail"
}

# The Make path of each generated C source, as a lane key. The lane outputs a
# generated file under its Make path (tools/analysis.bzl, GENERATED_MAKE_PATHS).
generated_keys() {
    sed -n '/^GENERATED_MAKE_PATHS = {/,/^}/p' "$ROOT/tools/analysis.bzl" \
        | sed -n 's|^[[:space:]]*"[^"]*":[[:space:]]*"\([^"]*\.c\)",.*|\1|p' \
        | sed 's|/|__|g'
}

self_test() {
    local t status=0 out
    t="$(mktemp -d)"
    trap 'rm -rf "$t"' RETURN
    printf '%s\n' src__ast__ast.c src__runtime__channels.c src__parser__parser.tab.c \
        | LC_ALL=C sort >"$t/want_keys"
    cp "$t/want_keys" "$t/good"

    expect() { # expect <label> <pass|fail> <must appear in output> <want> <gcc> <tidy> <cppcheck>
        local label="$1" verdict="$2" needle="$3"
        shift 3
        out="$(compare "$1" "$t/want_keys" "$t/$2" "$t/$3" "$4" 2>&1)"
        local rc=$?
        if [ "$verdict" = pass ] && [ "$rc" -ne 0 ]; then
            echo "self-test FAIL: $label: a complete set was refused: $out"
            status=1
        elif [ "$verdict" = fail ] && [ "$rc" -eq 0 ]; then
            echo "self-test FAIL: $label: a defect passed"
            status=1
        elif [ -n "$needle" ] && ! grep -qF -- "$needle" <<<"$out"; then
            echo "self-test FAIL: $label: the verdict does not name '$needle': $out"
            status=1
        else
            echo "    ok: $label"
        fi
    }

    grep -v 'channels' "$t/good" >"$t/no_channels"
    grep -v 'parser.tab' "$t/good" >"$t/no_parser"
    # The count held: the parser output is missing, and an unrelated file fills it.
    { cat "$t/no_parser"; echo src__other__filler.c; } | LC_ALL=C sort >"$t/parser_swapped"
    { cat "$t/good"; echo src__other__extra.c; } | LC_ALL=C sort >"$t/surplus"

    expect "a complete set passes" pass "" 3 good good 1
    expect "a missing gcc output is named" fail "src__runtime__channels.c" 3 no_channels good 1
    expect "a missing clang-tidy output is named" fail "src__runtime__channels.c" 3 good no_channels 1
    expect "a missing parser output is named although the count holds" fail \
        "src__parser__parser.tab.c" 3 parser_swapped good 1
    expect "a surplus output is named" fail "src__other__extra.c" 3 surplus good 1
    expect "no cppcheck.sarif fails" fail "0 cppcheck.sarif" 3 good good 0
    expect "two cppcheck.sarif fail" fail "2 cppcheck.sarif" 3 good good 2

    # The key list reads the real map: the generated parser is in it.
    if [ "$(generated_keys)" != "src__parser__parser.tab.c" ]; then
        echo "self-test FAIL: generated_keys gave '$(generated_keys)', want src__parser__parser.tab.c"
        status=1
    else
        echo "    ok: generated_keys reads GENERATED_MAKE_PATHS"
    fi

    if [ "$status" -ne 0 ]; then
        echo "$NAME --self-test: FAIL"
        return 1
    fi
    echo "$NAME --self-test: PASS"
}

if [ "${1:-}" = "--self-test" ]; then
    self_test
    exit $?
fi
[ "$#" -eq 0 ] || { echo "usage: $0 [--self-test]" >&2; exit 2; }

BAZEL="${BAZEL:-$ROOT/tools/bazel_local.sh}"
read -r -a BFLAGS <<<"${BAZEL_FLAGS:-}"
TARGETS='//src/compiler:goo + //src/runtime:goo_runtime_archive'

tmp="$(mktemp -d)"
trap 'rm -rf "$tmp"' EXIT

if ! bazel query "filter('^//src/.*\\.c\$', deps($TARGETS))" >"$tmp/labels" 2>"$tmp/query.err"; then
    cat "$tmp/query.err" >&2
    echo "$NAME: FAIL (bazel query failed)"
    exit 2
fi
if ! bazel query "kind('generated file', filter('^//src/.*\\.c\$', deps($TARGETS)))" >"$tmp/generated" 2>>"$tmp/query.err"; then
    cat "$tmp/query.err" >&2
    echo "$NAME: FAIL (bazel query for generated files failed)"
    exit 2
fi
want="$(wc -l <"$tmp/labels")"
if [ "$want" -eq 0 ]; then
    echo "$NAME: FAIL (bazel query found no C source file; the query is broken)"
    exit 1
fi
# //src/runtime:channels.c -> src/runtime/channels.c -> src__runtime__channels.c
# The generated files come in under their Make path, not their label.
{
    grep -vxF -f "$tmp/generated" "$tmp/labels" \
        | sed -e 's|^//||' -e 's|:|/|' -e 's|/|__|g'
    generated_keys
} | LC_ALL=C sort >"$tmp/want_keys"
n_generated="$(wc -l <"$tmp/generated")"
n_keys_generated="$(generated_keys | wc -l)"
if [ "$n_generated" -ne "$n_keys_generated" ]; then
    echo "$NAME: FAIL (bazel query finds $n_generated generated C file(s), GENERATED_MAKE_PATHS names $n_keys_generated)"
    exit 1
fi
if [ "$(wc -l <"$tmp/want_keys")" -ne "$want" ]; then
    echo "$NAME: FAIL (the key list has $(wc -l <"$tmp/want_keys") entries, bazel query counts $want)"
    exit 1
fi

if ! "$BAZEL" build ${BFLAGS[@]+"${BFLAGS[@]}"} //tools/analysis:all_sarif >"$tmp/build.log" 2>&1; then
    tail -30 "$tmp/build.log" >&2
    echo "$NAME: FAIL (bazel build //tools/analysis:all_sarif failed)"
    exit 2
fi
if ! "$BAZEL" cquery ${BFLAGS[@]+"${BFLAGS[@]}"} --output=files //tools/analysis:all_sarif >"$tmp/files" 2>"$tmp/cquery.err"; then
    cat "$tmp/cquery.err" >&2
    echo "$NAME: FAIL (bazel cquery --output=files failed)"
    exit 2
fi

for lane in gcc clang-tidy; do
    grep -E "/analysis/$lane/[^/]+\\.sarif\$" "$tmp/files" | sed -e 's|.*/||' -e 's|\.sarif$||' \
        | LC_ALL=C sort >"$tmp/got_$lane"
done
cpp="$(grep -cE '/cppcheck\.sarif$' "$tmp/files")"

if ! compare "$want" "$tmp/want_keys" "$tmp/got_gcc" "$tmp/got_clang-tidy" "$cpp"; then
    exit 1
fi
echo "$NAME: PASS (//tools/analysis:all_sarif: $want files in the gcc lane, $want in the clang-tidy lane, one cppcheck.sarif)"
