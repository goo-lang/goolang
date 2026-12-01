#!/usr/bin/env bash
# tool_id_test.sh -- Task 4B item A1 of the Bazel verify-core stage 2 plan.
#
# The key of each analyser action (gcc, clang-tidy, cppcheck) must change when
# the version of the tool that the action runs changes, in CI and on a
# workstation. The mechanism is GOO_ANALYSIS_FP, a --repo_env value that names
# the gcc and cppcheck version lines (tools/analysis/lane.py tool-id). A
# repository rule writes it to a file that only the gcc and cppcheck actions
# list as an input, so it is in no other action key. See tools/analysis.bzl,
# "THE TOOL IDENTITY".
#
# Checks, in this order (the cheap ones first):
#   0. The identity is in the key of NO compile action. `bazel aquery` of the
#      CppCompile actions of //src/ast/... is the same with two identity
#      values, and names no GOO_ANALYSIS_FP. The check has a positive control:
#      an --action_env value of the same name DOES show in that aquery.
#   0b. The identity holds the hash of each tool binary, so a package revision
#      that keeps the version line still changes it (two fake gcc with one
#      version line and different bytes give two identities).
#   1. No identity (empty value) FAILS with a message that names it.
#   2. An identity that does not name the real gcc and cppcheck version lines
#      FAILS: a stale or invented value must not give a cached PASS.
#   3. A changed identity re-runs every analyser action: the execution log of
#      the second build holds one non-cached spawn per file in each per-file
#      lane and one cppcheck spawn. The count comes from
#      --execution_log_json_file, not from wall time.
#   4. The same identity again re-runs none (the control: the count in 3 is
#      not "everything always re-runs").
#
# Usage: tools/analysis/tool_id_test.sh
#   BAZEL        the Bazel command (default tools/bazel_local.sh)
#   BAZEL_FLAGS  extra flags for the builds (CI: --config=ci)
#   TARGET       what to build (default //tools/analysis:all_sarif)
#   GOO_ANALYSIS_GCC  the lane gcc (default /usr/bin/gcc)
# Exit 0 when every check holds, 1 when one does not, 2 when the setup fails.
set -uo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
cd "$ROOT" || exit 2
BAZEL="${BAZEL:-$ROOT/tools/bazel_local.sh}"
read -r -a BFLAGS <<<"${BAZEL_FLAGS:-}"
TARGET="${TARGET:-//tools/analysis:all_sarif}"
NAME="tool-id-test"
VAR=GOO_ANALYSIS_FP

tmp="$(mktemp -d)"
trap 'rm -rf "$tmp"' EXIT

fail() {
    echo "$NAME: FAIL ($1)"
    exit 1
}

build() { # build <fp value> <log file> [extra bazel args]
    local fp="$1" log="$2"
    shift 2
    "$BAZEL" build ${BFLAGS[@]+"${BFLAGS[@]}"} "$TARGET" "--repo_env=$VAR=$fp" "$@" >"$log" 2>&1
}

compile_aquery() { # compile_aquery <out file> [extra bazel args]
    local out="$1"
    shift
    "$BAZEL" aquery ${BFLAGS[@]+"${BFLAGS[@]}"} 'mnemonic("CppCompile", //src/ast/...)' \
        --output=text "$@" >"$out" 2>"$out.err"
}

# 0b. A package revision keeps the version line. The identity must still change.
# PATH is scrubbed: the result must not depend on the PATH of the caller.
for n in a b a2; do
    printf '#!/bin/sh\necho "gcc (fake) 14.2.0"\n# build %s\n' "${n%2}" >"$tmp/gcc_$n"
    chmod +x "$tmp/gcc_$n"
done
tool_id_of() { env -i PATH=/usr/bin:/bin python3 -I tools/analysis/lane.py tool-id --gcc "$1"; }
id_a="$(tool_id_of "$tmp/gcc_a")" || fail "lane.py tool-id failed for a fake gcc"
id_b="$(tool_id_of "$tmp/gcc_b")" || fail "lane.py tool-id failed for a fake gcc"
id_a2="$(tool_id_of "$tmp/gcc_a2")" || fail "lane.py tool-id failed for a fake gcc"
[ "$id_a" != "$id_b" ] || fail "two gcc binaries with one version line and different bytes give one identity: $id_a"
[ "$id_a" = "$id_a2" ] || fail "two gcc binaries with the same bytes give two identities (the control): $id_a and $id_a2"
echo "    ok: a different binary with the same version line gives another identity"

# 0. The identity is in no compile action key.
compile_aquery "$tmp/aq_a.txt" "--repo_env=$VAR=gcc=A;cppcheck=A;" \
    || { tail -5 "$tmp/aq_a.txt.err" >&2; fail "bazel aquery of the compile actions failed"; }
compile_aquery "$tmp/aq_b.txt" "--repo_env=$VAR=gcc=B;cppcheck=B;" \
    || { tail -5 "$tmp/aq_b.txt.err" >&2; fail "bazel aquery of the compile actions failed"; }
grep -q "CppCompile" "$tmp/aq_a.txt" || fail "the aquery found no CppCompile action, so the check below proves nothing"
# The positive control: the instrument must be able to see the variable.
compile_aquery "$tmp/aq_c.txt" "--action_env=$VAR=control" \
    || { tail -5 "$tmp/aq_c.txt.err" >&2; fail "bazel aquery of the control failed"; }
grep -q "$VAR=control" "$tmp/aq_c.txt" \
    || fail "the control: an --action_env $VAR is not visible in the aquery text, so the check cannot see a leak"
if grep -q "$VAR" "$tmp/aq_a.txt"; then
    grep -m3 "$VAR" "$tmp/aq_a.txt" >&2
    fail "$VAR is in the environment of a CppCompile action, so a changed identity rebuilds the compiler"
fi
cmp -s "$tmp/aq_a.txt" "$tmp/aq_b.txt" \
    || { diff "$tmp/aq_a.txt" "$tmp/aq_b.txt" | head -10 >&2; fail "two identities give two CppCompile action descriptions"; }
echo "    ok: the identity is in no CppCompile action key (control: --action_env shows)"

# 1. No identity.
if build "" "$tmp/empty.log"; then
    fail "a build with an empty $VAR succeeded; it must stop and name the missing tool identity"
fi
grep -q "tool identity" "$tmp/empty.log" || {
    tail -20 "$tmp/empty.log" >&2
    fail "the build with an empty $VAR failed, but its output does not say 'tool identity'"
}
echo "    ok: an empty $VAR stops the build"

# 2. An identity that names neither tool.
if build "gcc=invented;cppcheck=invented;nonce=$$" "$tmp/wrong.log"; then
    fail "a build with an invented $VAR succeeded; the identity must name the real version lines"
fi
grep -q "tool identity" "$tmp/wrong.log" || {
    tail -20 "$tmp/wrong.log" >&2
    fail "the build with an invented $VAR failed, but its output does not say 'tool identity'"
}
echo "    ok: an identity that is not the real tool version stops the build"

# The real identity, with a nonce. The nonce keeps both values out of every
# disk cache, so "re-ran" cannot be a cache hit from an earlier run.
base="$(python3 -I tools/analysis/lane.py tool-id --gcc "${GOO_ANALYSIS_GCC:-/usr/bin/gcc}")" \
    || { echo "$NAME: FAIL (lane.py tool-id failed)"; exit 2; }
nonce="$(date +%s)-$$"
id_a="${base}nonce=A$nonce;"
id_b="${base}nonce=B$nonce;"

count() { # count <execution log> -> "gcc tidy cppcheck" non-cached spawns
    python3 -I - "$1" <<'PY'
import json, sys
with open(sys.argv[1], encoding="utf-8") as f:
    text = f.read()
# The log is one JSON object per spawn, concatenated.
dec = json.JSONDecoder()
i, n = 0, len(text)
counts = {"GooGccAnalyzer": 0, "GooClangTidy": 0, "GooCppcheck": 0}
while i < n:
    while i < n and text[i] in " \n\r\t,":
        i += 1
    if i >= n:
        break
    obj, i = dec.raw_decode(text, i)
    if obj.get("mnemonic") in counts and not obj.get("cacheHit"):
        counts[obj["mnemonic"]] += 1
# A build that runs no spawn leaves an empty log. The reader is proved on the
# second build, which must count 72 72 1; an empty log here is a true zero.
print(counts["GooGccAnalyzer"], counts["GooClangTidy"], counts["GooCppcheck"])
PY
}

build "$id_a" "$tmp/a.log" || {
    tail -30 "$tmp/a.log" >&2
    echo "$NAME: FAIL (build with the real identity failed)"
    exit 2
}

# The expected count: one spawn per C file in each per-file lane.
want="$(bazel query "filter('^//src/.*\\.c\$', deps(//src/compiler:goo + //src/runtime:goo_runtime_archive))" 2>/dev/null | wc -l)"
[ "$want" -gt 0 ] || { echo "$NAME: FAIL (bazel query found no C file)"; exit 2; }

build "$id_b" "$tmp/b.log" --execution_log_json_file="$tmp/b.json" || {
    tail -30 "$tmp/b.log" >&2
    echo "$NAME: FAIL (second build failed)"
    exit 2
}
read -r g t c < <(count "$tmp/b.json") || { echo "$NAME: FAIL (cannot read the execution log)"; exit 2; }
[ "$g" -eq "$want" ] && [ "$t" -eq 0 ] && [ "$c" -eq 1 ] \
    || fail "a changed $VAR re-ran gcc=$g clang-tidy=$t cppcheck=$c actions, want $want 0 1 (clang-tidy is the pinned LLVM and needs no identity)"
echo "    ok: a changed $VAR re-ran gcc=$g clang-tidy=$t cppcheck=$c actions"

build "$id_b" "$tmp/c.log" --execution_log_json_file="$tmp/c.json" || {
    tail -30 "$tmp/c.log" >&2
    echo "$NAME: FAIL (third build failed)"
    exit 2
}
read -r g t c < <(count "$tmp/c.json") || { echo "$NAME: FAIL (cannot read the execution log)"; exit 2; }
[ -e "$tmp/c.json" ] || fail "the third build wrote no execution log file"
[ "$g" -eq 0 ] && [ "$t" -eq 0 ] && [ "$c" -eq 0 ] \
    || fail "the same $VAR re-ran gcc=$g clang-tidy=$t cppcheck=$c actions, want 0 0 0"
echo "    ok: the same $VAR re-ran no action"

echo "$NAME: PASS (the identity is in no compile key; empty and invented identity stop the build; a changed identity re-ran $want gcc and 1 cppcheck actions, no clang-tidy; an unchanged one re-ran 0)"
