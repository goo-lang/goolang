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

root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"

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

  echo "fixture-determinism-probe self-test: PASS (identical=0, one-byte diff=1 and named, empty=2)"
}

# golden_fixtures: print the fixture paths of the golden family, read from the
# Make recipes (the source of truth until the recipes go). Inline fixtures of
# asi-gocompat-probe are written into $1.
golden_fixtures() {
  local scratch="$1" gate
  while IFS=$'\t' read -r gate fam _; do
    [ "$fam" = "fixture probe (golden)" ] || continue
    if [ "$gate" = "asi-gocompat-probe" ]; then
      local line
      grep -E "^	@printf '.*' > build/gc_[a-z_]+\.goo\$" "$root/Makefile" |
      while IFS= read -r line; do
        line="${line#	@}"
        line="${line//build\//$scratch/}"
        eval "$line"
      done
      ls "$scratch"/gc_*.goo
      continue
    fi
    # the recipe line: $(COMPILER) -o build/NAME examples/NAME.goo
    awk -v g="$gate:" 'index($0,g)==1{f=1;next} f&&/^\t/{print;next} f{exit}' "$root/Makefile" |
      sed -n 's|.*COMPILER)[^ ]* -o build/[A-Za-z0-9_]* \(examples/[A-Za-z0-9_]*\.goo\)$|\1|p' |
      sed "s|^|$root/|"
  done < "$root/tools/families.tsv"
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
  [ -x "$goo" ] || { echo "fixture-determinism-probe: no compiler at $goo" >&2; exit 2; }
  local scratch
  scratch="$(mktemp -d)" || exit 2
  if [ -z "${DETERMINISM_KEEP:-}" ]; then trap "rm -rf '$scratch'" EXIT; else echo "scratch: $scratch" >&2; fi
  local -a fixtures=()
  case "${1:-}" in
    "") mkdir -p "$scratch/inline"; mapfile -t fixtures < <(golden_fixtures "$scratch/inline") ;;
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
