#!/usr/bin/env bash
# fixture_split_cache_check.sh: a change to the compiler that leaves every
# fixture binary byte-identical must re-run every fixture BUILD action and no
# fixture RUN test (spec D10, 6.6; plan Task 6 Step 3).
#
# Why: a run test that lists `goo` in `data` re-runs on every compiler edit,
# whatever the edit did to the fixtures. The split gives the run test the built
# binary instead of the compiler, so its cache key moves only when the binary
# moves.
#
# MANUAL TOOL. It edits src/codegen/codegen.c (it adds one comment line) and
# restores the file in every exit path. It is NOT in //:verify_core and NOT in
# `make verify-core`: a gate must not edit the source tree.
#
# Usage (from the repository root):
#   tools/fixture_split_cache_check.sh [--targets "T1 T2 ..."] [--config=hermetic]
#                                      [--jobs N]
#   tools/fixture_split_cache_check.sh --self-test
#
#   --targets  the run-test targets to check. Default: every sh_test of
#              //tests/probes that carries the tag goo_fixture_test.
#   Extra bazel flags (--config=..., --output_base is a startup flag: set
#   BAZEL_STARTUP="--output_base=/mnt/ssd2/..." in the environment).
#
# Steps:
#   1. bazel test TARGETS            (fills the cache; every test must pass)
#   2. sha256 of bazel-bin goo       (digest A)
#   3. append one comment line to src/codegen/codegen.c. With -g a new line
#      moves the DWARF line table of goo, so the digest must change.
#   4. build goo again, digest B. A == B -> exit 2 "edit did not change goo"
#      and NO verdict: an edit that leaves goo byte-identical re-runs no
#      fixture build, and the check would fail for the wrong reason.
#   5. bazel test TARGETS again, with --build_event_json_file and
#      --build_event_publish_all_actions. The counts come from that file:
#        tests   = testResult events, cachedLocally true / total
#        builds  = actionCompleted events of mnemonic GooFixtureBuild
#   6. PASS only when 100% of the tests are cached AND the builds that ran
#      equal the number of build actions (each fixture build ran again).
#
# Exit: 0 PASS, 1 FAIL (counts printed), 2 no verdict (harness problem, or the
# edit did not change goo).
set -uo pipefail

root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"

# count_events FILE: print "TESTS CACHED BUILDS" read from a BEP JSON file.
# Pure function of the file, so the self-test can feed it a hand-made one.
count_events() {
  python3 -I - "$1" <<'PY'
import json, sys
tests = cached = builds = 0
seen_builds = set()
with open(sys.argv[1]) as f:
    for line in f:
        line = line.strip()
        if not line:
            continue
        ev = json.loads(line)
        ident = ev.get("id", {})
        if "testResult" in ident:
            tests += 1
            if ev.get("testResult", {}).get("cachedLocally"):
                cached += 1
        elif "actionCompleted" in ident:
            if ev.get("action", {}).get("type") == "GooFixtureBuild":
                seen_builds.add((ident["actionCompleted"].get("label", ""),
                                 ident["actionCompleted"].get("primaryOutput", "")))
print(tests, cached, len(seen_builds))
PY
}

# verdict TESTS CACHED BUILDS EXPECTED_BUILDS: print the verdict line, return
# 0 for PASS and 1 for FAIL.
verdict() {
  local tests="$1" cached="$2" builds="$3" want="$4"
  if [ "$tests" -eq 0 ]; then
    echo "NO VERDICT: the event file holds no test result" >&2
    return 2
  fi
  if [ "$cached" -eq "$tests" ] && [ "$builds" -eq "$want" ]; then
    echo "PASS: tests cached $cached/$tests, fixture builds re-run $builds/$want"
    return 0
  fi
  echo "FAIL: tests cached $cached/$tests (want all), fixture builds re-run $builds/$want"
  return 1
}

self_test() {
  PATH=/usr/bin:/bin
  export PATH
  local t rc
  t="$(mktemp -d)" || exit 2
  # shellcheck disable=SC2064  # expand now: $t is a local and is gone when the trap fires
  trap "rm -rf '$t'" EXIT
  # Two tests cached, two fixture builds executed.
  cat > "$t/green.json" <<'EOF'
{"id":{"testResult":{"label":"//a:t1","run":1}},"testResult":{"cachedLocally":true}}
{"id":{"testResult":{"label":"//a:t2","run":1}},"testResult":{"cachedLocally":true}}
{"id":{"actionCompleted":{"label":"//a:b1","primaryOutput":"o1"}},"action":{"success":true,"type":"GooFixtureBuild"}}
{"id":{"actionCompleted":{"label":"//a:b2","primaryOutput":"o2"}},"action":{"type":"GooFixtureBuild"}}
EOF
  read -r tests cached builds < <(count_events "$t/green.json")
  verdict "$tests" "$cached" "$builds" 2 >/dev/null; rc=$?
  [ "$rc" -eq 0 ] || { echo "self-test FAIL: green input gave $rc, not 0 (counts $tests $cached $builds)" >&2; exit 1; }
  # One test re-ran: red.
  python3 -I - "$t/green.json" "$t/redtest.json" <<'PY'
import sys
lines = open(sys.argv[1]).read().split("\n")
lines[1] = lines[1].replace("true", "false")
open(sys.argv[2], "w").write("\n".join(lines))
PY
  read -r tests cached builds < <(count_events "$t/redtest.json")
  verdict "$tests" "$cached" "$builds" 2 >/dev/null; rc=$?
  [ "$rc" -eq 1 ] || { echo "self-test FAIL: a re-run test gave $rc, not 1" >&2; exit 1; }
  # One build did not re-run: red.
  grep -v '"o2"' "$t/green.json" > "$t/redbuild.json"
  read -r tests cached builds < <(count_events "$t/redbuild.json")
  verdict "$tests" "$cached" "$builds" 2 >/dev/null; rc=$?
  [ "$rc" -eq 1 ] || { echo "self-test FAIL: a missing build gave $rc, not 1" >&2; exit 1; }
  # No test result at all: no verdict.
  : > "$t/empty.json"
  read -r tests cached builds < <(count_events "$t/empty.json")
  verdict "$tests" "$cached" "$builds" 2 >/dev/null 2>&1; rc=$?
  [ "$rc" -eq 2 ] || { echo "self-test FAIL: an empty event file gave $rc, not 2" >&2; exit 1; }
  echo "fixture_split_cache_check self-test: PASS (green=0, re-run test=1, missing build=1, empty=2)"
}

main() {
  local targets="" extra=() jobs=""
  while [ $# -gt 0 ]; do
    case "$1" in
      --self-test) self_test; exit $? ;;
      --targets) targets="$2"; shift 2 ;;
      --jobs) jobs="$2"; shift 2 ;;
      *) extra+=("$1"); shift ;;
    esac
  done
  cd "$root" || exit 2
  codegen=src/codegen/codegen.c   # global: the EXIT trap runs after main returns
  git diff --quiet -- "$codegen" || { echo "NO VERDICT: $codegen has uncommitted changes" >&2; exit 2; }

  # tools/bazel_local.sh reads BAZEL_STARTUP (for example --output_base=...).
  local bz=tools/bazel_local.sh
  if [ -z "$targets" ]; then
    # shellcheck disable=SC2086  # BAZEL_STARTUP is a word list
    targets="$(bazel ${BAZEL_STARTUP:-} query 'attr(tags, goo_fixture_test, kind(sh_test, //tests/probes:all))' 2>/dev/null | tr '\n' ' ')"
  fi
  if [ -z "${targets// /}" ]; then
    echo "NO VERDICT: the target list is empty" >&2
    exit 2
  fi
  # shellcheck disable=SC2206  # a space-separated list of labels
  local tlist=($targets)

  tmp="$(mktemp -d)" || exit 2   # global, like codegen: the EXIT trap reads it
  restore() { git checkout -q -- "$codegen" 2>/dev/null; rm -rf "${tmp:-}"; }
  trap restore EXIT INT TERM

  local jobflag=()
  [ -z "$jobs" ] || jobflag=(--local_test_jobs="$jobs")

  echo "step 1: fill the cache (${#tlist[@]} targets)"
  "$bz" test "${jobflag[@]}" "${extra[@]}" "${tlist[@]}" || { echo "NO VERDICT: the first run failed" >&2; exit 2; }

  "$bz" build "${extra[@]}" //src/compiler:goo || { echo "NO VERDICT: goo did not build" >&2; exit 2; }
  local goo_path digest_a digest_b
  goo_path="$("$bz" cquery "${extra[@]}" --output=files //src/compiler:goo 2>/dev/null | head -1)"
  [ -n "$goo_path" ] && [ -f "$goo_path" ] || { echo "NO VERDICT: cannot find the goo binary" >&2; exit 2; }
  digest_a="$(sha256sum "$goo_path" | cut -d' ' -f1)"

  echo "step 3: add one comment line to $codegen"
  printf '/* fixture_split_cache_check: a line that changes no code */\n' >> "$codegen"

  "$bz" build "${extra[@]}" //src/compiler:goo || { echo "NO VERDICT: goo did not build after the edit" >&2; exit 2; }
  digest_b="$(sha256sum "$goo_path" | cut -d' ' -f1)"
  if [ "$digest_a" = "$digest_b" ]; then
    echo "edit did not change goo (digest $digest_a); no verdict" >&2
    exit 2
  fi
  echo "goo digest changed: ${digest_a:0:12} -> ${digest_b:0:12}"

  echo "step 5: run the tests again, read the counts from the build events"
  "$bz" test "${jobflag[@]}" "${extra[@]}" \
    --build_event_json_file="$tmp/bep.json" --build_event_publish_all_actions \
    "${tlist[@]}"
  local rc=$?
  if [ "$rc" -ne 0 ]; then
    echo "NO VERDICT: the second run failed (exit $rc)" >&2
    exit 2
  fi
  local tests cached builds want
  read -r tests cached builds < <(count_events "$tmp/bep.json")
  # One build action for each fixture test.
  want="${#tlist[@]}"
  verdict "$tests" "$cached" "$builds" "$want"
}

main "$@"
