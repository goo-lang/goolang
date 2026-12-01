#!/usr/bin/env bash
# tool_id_test.sh -- Task 4B item A1 of the Bazel verify-core stage 2 plan.
#
# The key of each analyser action (gcc, clang-tidy, cppcheck) must change when
# the version of the tool that the action runs changes, in CI and on a
# workstation. The mechanism is GOO_ANALYSIS_FP, an --action_env value that
# names the gcc and cppcheck version lines (tools/analysis/lane.py tool-id).
# See tools/analysis.bzl, "THE TOOL IDENTITY".
#
# Checks, in this order (the cheap ones first):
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
    "$BAZEL" build ${BFLAGS[@]+"${BFLAGS[@]}"} "$TARGET" "--action_env=$VAR=$fp" "$@" >"$log" 2>&1
}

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
[ "$g" -eq "$want" ] && [ "$t" -eq "$want" ] && [ "$c" -eq 1 ] \
    || fail "a changed $VAR re-ran gcc=$g clang-tidy=$t cppcheck=$c actions, want $want $want 1"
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

echo "$NAME: PASS (empty and invented identity stop the build; a changed identity re-ran $want+$want+1 actions; an unchanged one re-ran 0)"
