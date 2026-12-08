#!/usr/bin/env bash
# fixture-determinism-probe: a fixture that bin/goo compiles and links twice,
# in two directories with different absolute paths AND different path lengths,
# gives byte-identical binaries.
#
# Why: the compile/run split (spec D10) caches a run test on the digest of the
# built binary. Bazel runs each build action in its own sandbox path. A binary
# that embeds its build path (DWARF, __FILE__, an assert string) would then
# change its digest with no source change, and the run test would never hit the
# cache. A fixture that fails here is not split until it passes.
#
# Usage:
#   fixture_determinism_probe.sh                 the 47 golden-family fixtures
#   fixture_determinism_probe.sh FIXTURE.goo...  the named fixtures
#   fixture_determinism_probe.sh --all-golden    every examples/*.goo that has an
#                                                .expected.txt (information)
#   fixture_determinism_probe.sh --compare A B   compare the files of two dirs
#   fixture_determinism_probe.sh --self-test
# Env: GOO (default bin/goo), GOOROOT (default the repo root),
#      DETERMINISM_KEEP=1 keeps the scratch directory.
# Exit: 0 all identical, 1 a fixture differs or a build failed, 2 usage error
#       or an empty fixture list.
set -uo pipefail

# Under Bazel this script runs as <runfiles>/_main/tests/probes/<target>, so the
# directory of $0 is not the tree: the runfiles root is.
if [ -n "${TEST_SRCDIR:-}" ]; then
  root="$TEST_SRCDIR/${TEST_WORKSPACE:-_main}"
else
  root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
fi

# compare_dirs A B: each file of A must exist in B and be byte-identical.
# Names every fixture that differs. Exit 2 when A holds no file.
compare_dirs() {
  local a="$1" b="$2" n=0 bad=0 f
  for f in "$a"/*; do
    [ -e "$f" ] || continue
    n=$((n + 1))
    local name="${f##*/}"
    if [ ! -e "$b/$name" ]; then
      echo "DIFFERS: $name (missing from $b)" >&2
      bad=$((bad + 1))
    elif ! cmp -s "$f" "$b/$name"; then
      echo "DIFFERS: $name ($(cmp -l "$f" "$b/$name" 2>/dev/null | wc -l) bytes differ)" >&2
      bad=$((bad + 1))
    fi
  done
  if [ "$n" -eq 0 ]; then
    echo "fixture-determinism-probe: empty fixture list" >&2
    return 2
  fi
  [ "$bad" -eq 0 ] || return 1
  echo "fixture-determinism-probe: $n fixtures byte-identical"
}

self_test() {
  # No machine state: a fixed PATH, and only files made here.
  PATH=/usr/bin:/bin
  export PATH
  local t rc
  t="$(mktemp -d)" || exit 2
  # shellcheck disable=SC2064  # expand now: $t is a local and is gone when the trap fires
  trap "rm -rf '$t'" EXIT
  mkdir -p "$t/a" "$t/b" "$t/e1" "$t/e2"
  printf 'ELF-bytes-one\n' > "$t/a/fix_one"
  printf 'ELF-bytes-two\n' > "$t/a/fix_two"
  cp "$t/a/fix_one" "$t/b/fix_one"
  cp "$t/a/fix_two" "$t/b/fix_two"

  compare_dirs "$t/a" "$t/b" >/dev/null 2>&1; rc=$?
  if [ "$rc" -ne 0 ]; then echo "self-test FAIL: identical binaries gave exit $rc" >&2; exit 1; fi

  printf 'ELF-bytes-twX\n' > "$t/b/fix_two"
  local msg
  msg="$(compare_dirs "$t/a" "$t/b" 2>&1)"; rc=$?
  if [ "$rc" -ne 1 ]; then echo "self-test FAIL: a one-byte difference gave exit $rc, not 1" >&2; exit 1; fi
  case "$msg" in
    *"fix_two"*) ;;
    *) echo "self-test FAIL: the message does not name the fixture: $msg" >&2; exit 1 ;;
  esac
  case "$msg" in
    *"fix_one"*) echo "self-test FAIL: the message names an identical fixture" >&2; exit 1 ;;
  esac

  compare_dirs "$t/e1" "$t/e2" >/dev/null 2>&1; rc=$?
  if [ "$rc" -ne 2 ]; then echo "self-test FAIL: an empty list gave exit $rc, not 2" >&2; exit 1; fi

  # golden_fixtures reads a synthetic tree: a gate that gives no fixture must
  # make the list fail and name the gate (a dropped fixture reads as one more
  # PASS), and the same tree minus that gate must pass (the control).
  local g="$t/g" out
  mkdir -p "$g/tools" "$g/tests/probes/asi_gocompat" "$g/examples"
  : > "$g/examples/ok.goo"
  : > "$g/tests/probes/asi_gocompat/gc_one.goo"
  {
    printf 'gate\tfamily\tbazel_target\tred_control\n'
    printf 'ok-probe\tfixture probe (golden)\t//tests/probes:ok_probe\tx\n'
    printf 'asi-gocompat-probe\tfixture probe (golden)\t//tests/probes:asi_gocompat_probe\tx\n'
    printf 'other-probe\tother family\t//tests/probes:other_probe\tx\n'
  } > "$g/tools/families.tsv"
  printf 'goo_fixture(\n    name = "ok_probe",\n    src = "//examples:ok.goo",\n)\n' > "$g/tests/probes/BUILD"
  : > "$g/tests/probes/generated.bzl"
  out="$(golden_fixtures "$g" 2>&1)"; rc=$?
  if [ "$rc" -ne 0 ]; then echo "self-test FAIL: a complete synthetic tree gave exit $rc: $out" >&2; exit 1; fi
  case "$out" in
    *"examples/ok.goo"*"gc_one.goo"*) ;;
    *) echo "self-test FAIL: the fixture list lacks a fixture: $out" >&2; exit 1 ;;
  esac
  printf 'lost-probe\tfixture probe (golden)\t//tests/probes:lost_probe\tx\n' >> "$g/tools/families.tsv"
  out="$(golden_fixtures "$g" 2>&1)"; rc=$?
  if [ "$rc" -ne 1 ]; then echo "self-test FAIL: a gate with no fixture gave exit $rc, not 1" >&2; exit 1; fi
  case "$out" in
    *"no fixture found for lost-probe"*) ;;
    *) echo "self-test FAIL: the message does not name the gate: $out" >&2; exit 1 ;;
  esac
  case "$out" in
    *"ok-probe"*) echo "self-test FAIL: the message names a gate that has a fixture" >&2; exit 1 ;;
  esac
  # The asi gate with no case source is a missing fixture too.
  rm -f "$g/tests/probes/asi_gocompat/gc_one.goo"
  out="$(golden_fixtures "$g" 2>&1)"; rc=$?
  case "$out" in
    *"no fixture found for asi-gocompat-probe"*) ;;
    *) echo "self-test FAIL: an asi gate with no source was not named (exit $rc): $out" >&2; exit 1 ;;
  esac

  echo "fixture-determinism-probe self-test: PASS (identical=0, one-byte diff=1 and named, empty=2, gate without fixture=1 and named)"
}

# golden_fixtures: print the fixture paths of the golden family, read from the
# Bazel side (ruling R23): the `src` of each goo_fixture target in
# tests/probes/BUILD and tests/probes/generated.bzl, named by the row's
# bazel_target in tools/families.tsv. The Make recipes are not read: they are
# deleted. The cases of asi-gocompat-probe are the committed sources in
# tests/probes/asi_gocompat/. $1 is the root that holds tools/families.tsv and
# tests/probes (default: the repository root; the self-test gives a scratch one).
# Exit 1 when a gate of the family gives no fixture: a target that stops
# matching must not shrink the list in silence (a dropped fixture reads as one
# more PASS).
golden_fixtures() {
  local data="${1:-$root}"
  local gate fam target name out gates=0 missing=0 label f
  while IFS=$'\t' read -r gate fam target _; do
    [ "$fam" = "fixture probe (golden)" ] || continue
    gates=$((gates + 1))
    name="${target##*:}"
    if [ "$gate" = "asi-gocompat-probe" ]; then
      # An explicit loop: an unmatched glob stays a literal string, so each
      # name is checked to exist before it counts as a fixture.
      out=""
      for f in "$data"/tests/probes/asi_gocompat/gc_*.goo; do
        [ -e "$f" ] || continue
        out="${out:+$out$'\n'}$f"
      done
    else
      # the target: name = "NAME", then src = "//examples:X.goo" or "X.goo"
      label="$(awk -v n="$name" '
        $0 ~ "name = \"" n "\"," {f=1; next}
        f && /^[ \t]*src = / {gsub(/.*src = "|".*/, ""); print; exit}
        f && /^[ \t]*\)/ {exit}' "$data/tests/probes/BUILD" "$data/tests/probes/generated.bzl" 2>/dev/null)"
      out=""
      case "$label" in
        //*:*) out="$data/${label#//}"; out="${out%%:*}/${label##*:}" ;;
        ?*)    out="$data/tests/probes/$label" ;;
      esac
      [ -n "$out" ] && [ -e "$out" ] || out=""
    fi
    if [ -z "$out" ]; then
      echo "fixture-determinism-probe: no fixture found for $gate (target ${target:-none})" >&2
      missing=$((missing + 1))
      continue
    fi
    printf '%s\n' "$out"
  done < "$data/tools/families.tsv"
  if [ "$gates" -eq 0 ]; then
    echo "fixture-determinism-probe: tools/families.tsv has no 'fixture probe (golden)' gate" >&2
    return 1
  fi
  [ "$missing" -eq 0 ]
}

build_twice() {
  local goo="$1"; shift
  local scratch="$1"; shift
  # Different absolute path AND different length, so a build path in the binary
  # changes both the bytes and the layout.
  local da="$scratch/a/sandbox-1" db="$scratch/bbbbbbbbbbbbbbbbbbbb/much/longer/sandbox-22222"
  mkdir -p "$da/out" "$db/out" "$scratch/binA" "$scratch/binB"
  local f name bad=0
  for f in "$@"; do
    name="$(basename "$f" .goo)"
    local side d out
    for side in A B; do
      if [ "$side" = A ]; then d="$da"; else d="$db"; fi
      mkdir -p "$d/examples"
      cp "$f" "$d/examples/$name.goo"
      # Each build runs with its own directory as the current directory.
      if ! (cd "$d" && GOOROOT="${GOOROOT:-$root}" "$goo" -o "$d/out/$name" "examples/$name.goo" >"$d/out/$name.log" 2>&1); then
        # A multi-file fixture imports its sibling packages ("./name"): retry
        # with the whole directory of the fixture beside it.
        rm -rf "$d/examples"; mkdir -p "$d/examples"
        cp -R "$(dirname "$f")/." "$d/examples/"
        if ! (cd "$d" && GOOROOT="${GOOROOT:-$root}" "$goo" -o "$d/out/$name" "examples/$name.goo" >"$d/out/$name.log" 2>&1); then
          echo "BUILD FAILED: $name (side $side)" >&2
          sed 's/^/  /' "$d/out/$name.log" >&2
          bad=$((bad + 1))
          continue 2
        fi
      fi
      cp "$d/out/$name" "$scratch/bin$side/$name"
    done
  done
  compare_dirs "$scratch/binA" "$scratch/binB" || return $?
  [ "$bad" -eq 0 ] || return 1
}

main() {
  case "${1:-}" in
    --self-test) self_test; exit $? ;;
    --compare)
      [ $# -eq 3 ] || { echo "usage: --compare DIR_A DIR_B" >&2; exit 2; }
      compare_dirs "$2" "$3"; exit $? ;;
  esac
  local goo="${GOO:-$root/bin/goo}"
  # A Bazel sh_test names the compiler and the runtime archive with paths
  # relative to the runfiles root, and build_twice changes directory before it
  # runs the compiler. An absolute path survives that.
  case "$goo" in /*) ;; *) goo="$PWD/$goo" ;; esac
  case "${GOO_RUNTIME:-}" in ''|/*) ;; *) GOO_RUNTIME="$PWD/$GOO_RUNTIME"; export GOO_RUNTIME ;; esac
  [ -x "$goo" ] || { echo "fixture-determinism-probe: no compiler at $goo" >&2; exit 2; }
  local scratch
  scratch="$(mktemp -d)" || exit 2
  # shellcheck disable=SC2064  # expand now: $scratch is a local
  if [ -z "${DETERMINISM_KEEP:-}" ]; then trap "rm -rf '$scratch'" EXIT; else echo "scratch: $scratch" >&2; fi
  local -a fixtures=()
  case "${1:-}" in
    "")
      golden_fixtures > "$scratch/list" || exit 1
      mapfile -t fixtures < "$scratch/list" ;;
    --all-golden)
      local e
      for e in "$root"/examples/*.expected.txt; do
        [ -e "${e%.expected.txt}.goo" ] && fixtures+=("${e%.expected.txt}.goo")
      done ;;
    *) fixtures=("$@") ;;
  esac
  if [ "${#fixtures[@]}" -eq 0 ]; then
    echo "fixture-determinism-probe: empty fixture list" >&2
    exit 2
  fi
  build_twice "$goo" "$scratch" "${fixtures[@]}"
}
main "$@"
