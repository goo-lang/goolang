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
# source path, so it is checked by the count only.
#
# Usage: tools/analysis/lane_count_test.sh
#   BAZEL  the Bazel command (default: tools/bazel_local.sh, the wrapper that
#          make uses, so the host fingerprint is in every action key)
#
# Exit 0 when every check holds, 1 when one does not, 2 when Bazel fails.
set -uo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
cd "$ROOT" || exit 2
BAZEL="${BAZEL:-$ROOT/tools/bazel_local.sh}"
TARGETS='//src/compiler:goo + //src/runtime:goo_runtime_archive'
NAME="lane-count-test"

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
grep -vxF -f "$tmp/generated" "$tmp/labels" \
    | sed -e 's|^//||' -e 's|:|/|' -e 's|/|__|g' | LC_ALL=C sort >"$tmp/want_keys"

if ! "$BAZEL" build //tools/analysis:all_sarif >"$tmp/build.log" 2>&1; then
    tail -30 "$tmp/build.log" >&2
    echo "$NAME: FAIL (bazel build //tools/analysis:all_sarif failed)"
    exit 2
fi
if ! "$BAZEL" cquery --output=files //tools/analysis:all_sarif >"$tmp/files" 2>"$tmp/cquery.err"; then
    cat "$tmp/cquery.err" >&2
    echo "$NAME: FAIL (bazel cquery --output=files failed)"
    exit 2
fi

fail=0
for lane in gcc clang-tidy; do
    grep -E "/analysis/$lane/[^/]+\\.sarif\$" "$tmp/files" | sed -e 's|.*/||' -e 's|\.sarif$||' \
        | LC_ALL=C sort >"$tmp/got_$lane"
    got="$(wc -l <"$tmp/got_$lane")"
    if [ "$got" -ne "$want" ]; then
        echo "$NAME: FAIL ($lane lane: $got outputs, bazel query counts $want source files)"
        fail=1
    fi
    missing="$(LC_ALL=C comm -23 "$tmp/want_keys" "$tmp/got_$lane")"
    if [ -n "$missing" ]; then
        echo "$NAME: FAIL ($lane lane: no output for these source files)"
        printf '    %s\n' $missing
        fail=1
    fi
    if [ "$fail" -eq 0 ]; then
        echo "    ok: $lane lane has $got outputs for $want source files"
    fi
done
cpp="$(grep -cE '/cppcheck\.sarif$' "$tmp/files")"
if [ "$cpp" -ne 1 ]; then
    echo "$NAME: FAIL ($cpp cppcheck.sarif outputs, want exactly 1)"
    fail=1
else
    echo "    ok: one cppcheck.sarif"
fi

if [ "$fail" -ne 0 ]; then
    exit 1
fi
echo "$NAME: PASS (//tools/analysis:all_sarif: $want files in the gcc lane, $want in the clang-tidy lane, one cppcheck.sarif)"
