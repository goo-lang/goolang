#!/usr/bin/env bash
# superset-probe: a grow-only ratchet for "all valid Go is valid Goo".
#
# Measures how much of the pinned Go test corpus bin/goo accepts at three levels:
#   L1 parse      bin/goo --emit-ast-json P exits 0
#   L2 compile    bin/goo -o <tmp>/x P exits 0                  (120 s timeout, SUPERSET_BUILD_TIMEOUT)
#   L3 behaviour  binary exits 0, stdin /dev/null, stdout equals P.out when
#                 that file exists                              (10 s timeout)
# Ratchet files tests/superset/pass-L{1,2,3}.txt list the programs that passed.
# Check mode fails when a listed program stops passing. A new pass stays green.
#
# Usage: superset_probe.sh [--update | --self-test | --triage [--level 1|2|3] [--top N]]
# --triage is a report, not a gate. It groups the failing programs of one level by
# the first diagnostic line of stderr (L1, L2) or by the kind of failure (L3).
# It does not read or write the ratchet files.
# Env (used by --self-test): SUPERSET_CORPUS, SUPERSET_RATCHET_DIR, GOO_BIN.
#
# Bazel splits the check in two (tools/goo_probe.bzl, goo_corpus_results):
#   --build-one P REL RES BIN   L1 and L2 of ONE program, as a build action.
#       RES gets "REL l1 l2" and BIN the compiled program (empty when L2 fails).
#       It exits 0 whatever the verdict. L3 stays out of the action: it RUNS
#       the program, and a run depends on timing.
#   --aggregate DIR             read DIR/<rel>.res and DIR/<rel>.bin for every
#       program of the corpus, run L3 here, and make every check of the plain
#       check: the ratchet comparison and the non-empty L1 rule. A missing
#       result is a FAIL that names the program. No result at all is exit 2.
set -u

# Under Bazel this script runs as <runfiles>/_main/tests/probes/<target>, so
# the directory of $0 is not the tree: the runfiles root is.
if [ -n "${TEST_SRCDIR:-}" ]; then ROOT="$TEST_SRCDIR/${TEST_WORKSPACE:-_main}"; else ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd); fi
# The compiler passes the relative path lib/libgoo_runtime.a to the linker, so it
# links only from the repository root. This is a known compiler limit.
cd "$ROOT" || exit 2
export GOOROOT="$ROOT"
CORPUS=${SUPERSET_CORPUS:-$ROOT/third_party/go-test-corpus/go1.27.4}
RATCHET=${SUPERSET_RATCHET_DIR:-$ROOT/tests/superset}
GOO=${GOO_BIN:-$ROOT/bin/goo}
# The compile limit is a guard against a hang, not a verdict: turing.go takes
# about 31 s to compile (a compiler defect), so 20 s made it a permanent
# timeout. A timeout in --build-one fails the action (ruling R16, R17).
LIMIT=${SUPERSET_BUILD_TIMEOUT:-120}
# Programs that the compiler does not finish compiling (a defect, not a slow
# run), one per line: "<path under the corpus> <reason>". A listed program gets
# the short limit below, and a timeout is its FAIL result, because the hang is
# deterministic and a 120 s wait on each run would cost memory and time for
# nothing (ruling R19). Every other program keeps the long limit, and a timeout
# there fails the action (ruling R16). The aggregate refuses a listed program
# that is in pass-L2 or pass-L3: when the compiler is fixed, take the line out.
HANG_LIST=${SUPERSET_HANG_LIST:-$RATCHET/known-hang.txt}
HANG_LIMIT=${SUPERSET_HANG_TIMEOUT:-20}

# hang_names: the programs of the known-hang list, one per line.
hang_names() {
  [ -f "$HANG_LIST" ] || return 0
  sed -e '/^[[:space:]]*#/d' -e '/^[[:space:]]*$/d' -e 's/[[:space:]].*//' "$HANG_LIST"
}

# is_hang REL: exit 0 when REL is on the known-hang list.
is_hang() { hang_names | grep -qxF -- "$1"; }

# limit_for REL: the compile limit of one program, in seconds.
limit_for() { if is_hang "$1"; then echo "$HANG_LIMIT"; else echo "$LIMIT"; fi; }
export LC_ALL=C

# triage_group ERRFILE RC: the group of one failing compile. The first stderr line that
# matches the diagnostic header grammar gives "<severity>: <message>", with the
# position removed and quoted names and numbers replaced by a placeholder.
triage_group() {
  g=$(awk '
    function norm(t,   r, w) {
      r = ""
      while (match(t, /\047[^\047]*\047/)) {
        r = r substr(t, 1, RSTART - 1) "\047_\047"; t = substr(t, RSTART + RLENGTH)
      }
      t = r t; r = ""
      while (match(t, /[A-Za-z0-9_]+/)) {
        w = substr(t, RSTART, RLENGTH)
        if (w ~ /^(0[xX][0-9a-fA-F]+|[0-9]+)$/) w = "N"
        r = r substr(t, 1, RSTART - 1) w; t = substr(t, RSTART + RLENGTH)
      }
      return r t
    }
    /^[^ :]+:[0-9]+:[0-9]+: (fatal error|error|warning|note): / || /^goo: (fatal error|error|warning|note): / {
      sub(/^[^ :]+:[0-9]+:[0-9]+: /, ""); sub(/^goo: /, "")
      # The token after "unexpected" is the cause, so it stays.
      k = index($0, "unexpected \047")
      if (k > 0) {
        h = k + length("unexpected \047") - 1
        rest = substr($0, h + 1); q = index(rest, "\047")
        if (q > 0) { print norm(substr($0, 1, k - 1)) substr($0, k, h - k + 1 + q) norm(substr(rest, q + 1)); exit }
      }
      print norm($0); exit
    }' "$1" | tr '\t' ' ')
  if [ -n "$g" ]; then printf '%s' "$g"
  elif [ "$2" -eq 124 ]; then printf 'timeout (no diagnostic)'
  else printf 'exit %s (no diagnostic)' "$2"; fi
}

# The three steps of one program, shared by --one, --build-one and --run3 so
# that the action and the Make path cannot disagree on a verdict.
# l1_compile LIM P: parse to JSON. Exit status is the compiler's (124: timeout).
l1_compile() { timeout "$1" "$GOO" --emit-ast-json "$2" >/dev/null 2>&1; }
# l2_compile LIM P PROG: build to PROG. Status 0 only when PROG is non-empty.
l2_compile() {
  local rc
  timeout "$1" "$GOO" -o "$3" "$2" >/dev/null 2>&1; rc=$?
  if [ "$rc" -eq 0 ] && [ ! -s "$3" ]; then return 1; fi
  return "$rc"
}
# l3_run W P: run W/prog in W and compare with the .out of P. Status 0 = pass.
# The group silences the shell's "Floating point exception" job message.
l3_run() {
  local out="${2%.go}.out"
  { (cd "$1" && timeout 10 ./prog </dev/null >"$1/stdout" 2>/dev/null); } 2>/dev/null || return 1
  [ ! -f "$out" ] || cmp -s "$1/stdout" "$out"
}

# --build-one P REL RES BIN: the Bazel action. See the header.
if [ "${1:-}" = "--build-one" ]; then
  [ $# -eq 5 ] || { echo "usage: $0 --build-one P REL RES BIN" >&2; exit 2; }
  p=$2 rel=$3 res=$4 bin=$5
  l1=0 l2=0
  w=$(mktemp -d "${TMPDIR:-/tmp}/superset.XXXXXX") || exit 2
  # A timeout is not a verdict. Bazel does not cache a failed action, so a
  # slow runner is tried again, and a cached FAIL result cannot pin a
  # timeout (ruling R16). The message names the fixture and the limit.
  lim=$(limit_for "$rel"); hang=0; is_hang "$rel" && hang=1
  l1_compile "$lim" "$p"; rc=$?
  if [ "$rc" -eq 124 ] && [ "$hang" -eq 0 ]; then
    echo "superset-probe --build-one: $rel timed out at L1 (limit $lim s)" >&2
    rm -rf "$w"; exit 1
  fi
  if [ "$rc" -eq 0 ]; then l1=1; fi
  : >"$bin"
  l2_compile "$lim" "$p" "$w/prog"; rc=$?
  if [ "$rc" -eq 124 ] && [ "$hang" -eq 0 ]; then
    echo "superset-probe --build-one: $rel timed out at L2 (limit $lim s)" >&2
    rm -rf "$w"; exit 1
  fi
  if [ "$rc" -eq 0 ]; then
    l2=1
    cp "$w/prog" "$bin"
  fi
  rm -rf "$w"
  echo "$rel $l1 $l2" >"$res"
  exit 0
fi

# --run3 DIR P: print "<rel> <l1> <l2> <l3>" for one program, from its result
# in DIR. Runs inside xargs, with the timeout of --one.
if [ "${1:-}" = "--run3" ]; then
  dir=$2 p=$3
  rel=${p#"$CORPUS"/}
  read -r _ l1 l2 <"$dir/$rel.res"
  l3=0
  if [ "$l2" = 1 ]; then
    w=$(mktemp -d "${TMPDIR:-/tmp}/superset.XXXXXX") || exit 2
    cp "$dir/$rel.bin" "$w/prog" && chmod +x "$w/prog"
    if l3_run "$w" "$p"; then l3=1; fi
    rm -rf "$w"
  fi
  echo "$rel $l1 $l2 $l3"
  exit 0
fi

# --one P: print "<rel> <l1> <l2> <l3>" for one program. Runs inside xargs.
if [ "${1:-}" = "--one" ]; then
  p=$2
  rel=${p#"$CORPUS"/}
  l1=0 l2=0 l3=0
  lim=$(limit_for "$rel")
  w=$(mktemp -d "${TMPDIR:-/tmp}/superset.XXXXXX") || exit 2
  if l1_compile "$lim" "$p"; then l1=1; fi
  if l2_compile "$lim" "$p" "$w/prog"; then
    l2=1
    if l3_run "$w" "$p"; then l3=1; fi
  fi
  rm -rf "$w"
  echo "$rel $l1 $l2 $l3"
  exit 0
fi

# --triage-one LEVEL P: print "<rel>\t<group>" for one program. The group is empty
# when the program passes LEVEL. Runs inside xargs, with the same timeouts as --one.
if [ "${1:-}" = "--triage-one" ]; then
  lvl=$2 p=$3
  rel=${p#"$CORPUS"/}
  w=$(mktemp -d "${TMPDIR:-/tmp}/superset.XXXXXX") || exit 2
  group=""
  lim=$(limit_for "$rel")
  if [ "$lvl" = 1 ]; then
    timeout "$lim" "$GOO" --emit-ast-json "$p" >/dev/null 2>"$w/err"; rc=$?
  else
    timeout "$lim" "$GOO" -o "$w/prog" "$p" >/dev/null 2>"$w/err"; rc=$?
  fi
  if [ "$lvl" = 3 ] && [ "$rc" -eq 0 ]; then
    out="${p%.go}.out"
    { (cd "$w" && timeout 10 ./prog </dev/null >"$w/stdout" 2>/dev/null; echo $? >"$w/rc"); } 2>/dev/null
    rc=$(cat "$w/rc" 2>/dev/null || echo 1)
    if [ "$rc" -eq 124 ]; then group="timeout"
    elif [ "$rc" -ne 0 ]; then group="exit $rc"
    elif [ -f "$out" ] && ! cmp -s "$w/stdout" "$out"; then group="stdout differs"
    fi
  elif [ "$rc" -ne 0 ]; then
    if [ "$lvl" = 3 ]; then
      group="compile failed"
    else
      group=$(triage_group "$w/err" "$rc")
    fi
  fi
  rm -rf "$w"
  printf '%s\t%s\n' "$rel" "$group"
  exit 0
fi

# run_all [RUNNER_ARG...]: fill $RES with one line per program, sorted. The default
# runner is --one. --triage uses --triage-one LEVEL.
run_all() {
  RES=$(mktemp "${TMPDIR:-/tmp}/superset-res.XXXXXX") || return 2
  if [ ! -d "$CORPUS" ]; then
    echo "superset-probe: FAIL (corpus folder missing: $CORPUS)"; return 1
  fi
  find "$CORPUS" -name '*.go' | LC_ALL=C sort >"$RES.list"
  if [ ! -s "$RES.list" ]; then
    echo "superset-probe: FAIL (corpus holds no .go file: $CORPUS)"; return 1
  fi
  if [ ! -x "$GOO" ]; then
    echo "superset-probe: FAIL (compiler missing: $GOO)"; return 1
  fi
  export CORPUS GOO GOOROOT
  xargs -P "$(nproc)" -n 1 -a "$RES.list" "${BASH_SOURCE[0]}" "${@:---one}" | LC_ALL=C sort >"$RES"
  want=$(wc -l <"$RES.list")
  got=$(wc -l <"$RES")
  rm -f "$RES.list"
  if [ "$got" -ne "$want" ] || [ "$got" -eq 0 ]; then
    echo "superset-probe: FAIL (result list has $got lines for $want programs)"; return 1
  fi
  return 0
}

# level_list N: paths that pass level N (1-3), sorted.
level_list() { awk -v c=$(( $1 + 1 )) '$c == 1 { print $1 }' "$RES" | LC_ALL=C sort; }

# aggregate_all DIR: fill $RES from the results in DIR, and run L3 for each
# program that compiled. Exit 2 for no result at all, 1 for a missing or
# malformed one.
aggregate_all() {
  dir=$1
  if [ ! -d "$CORPUS" ]; then
    echo "superset-probe: FAIL (corpus folder missing: $CORPUS)"; return 1
  fi
  if [ -z "$(find -L "$dir" -name '*.res' -print -quit 2>/dev/null)" ]; then
    echo "superset-probe: no result files under $dir" >&2; return 2
  fi
  RES=$(mktemp "${TMPDIR:-/tmp}/superset-res.XXXXXX") || return 2
  find "$CORPUS" -name '*.go' | LC_ALL=C sort >"$RES.list"
  if [ ! -s "$RES.list" ]; then
    echo "superset-probe: FAIL (corpus holds no .go file: $CORPUS)"; return 1
  fi
  bad=0
  while IFS= read -r p; do
    rel=${p#"$CORPUS"/}
    if [ ! -s "$dir/$rel.res" ]; then
      echo "superset-probe: FAIL ($rel: result file missing)"; bad=1; continue
    fi
    if ! grep -Eq '^[^ ]+ [01] [01]$' "$dir/$rel.res"; then
      echo "superset-probe: FAIL ($rel: malformed result file)"; bad=1; continue
    fi
    if awk '$3 == 1 { f = 1 } END { exit !f }' "$dir/$rel.res" && [ ! -s "$dir/$rel.bin" ]; then
      echo "superset-probe: FAIL ($rel: compiled program missing)"; bad=1
    fi
  done <"$RES.list"
  if [ "$bad" -ne 0 ]; then rm -f "$RES.list"; return 1; fi
  export CORPUS GOOROOT
  xargs -P "$(nproc)" -n 1 -a "$RES.list" "${BASH_SOURCE[0]}" --run3 "$dir" | LC_ALL=C sort >"$RES"
  want=$(wc -l <"$RES.list")
  got=$(wc -l <"$RES")
  rm -f "$RES.list"
  if [ "$got" -ne "$want" ] || [ "$got" -eq 0 ]; then
    echo "superset-probe: FAIL (result list has $got lines for $want programs)"; return 1
  fi
  return 0
}

# check_ratchet: compare the results in $RES with the ratchet files. The plain
# check and the Bazel aggregate share it, so they cannot disagree.
check_ratchet() {
  total=$(wc -l <"$RES")
  fail=0
  # A known-hang program must exist, and it must not be in pass-L2 or pass-L3.
  # It may be in pass-L1: the hang is in the compile (L2), not the parse.
  while IFS= read -r h; do
    [ -n "$h" ] || continue
    if [ ! -e "$CORPUS/$h" ]; then
      echo "superset-probe: FAIL (known-hang: $h is not in the corpus)"; fail=1
    fi
    for n in 2 3; do
      if [ -f "$RATCHET/pass-L$n.txt" ] && grep -qxF -- "$h" "$RATCHET/pass-L$n.txt"; then
        echo "superset-probe: FAIL (known-hang: $h is listed and is in pass-L$n.txt)"; fail=1
      fi
    done
  done < <(hang_names)
  declare -a counts
  for n in 1 2 3; do
    cur=$(mktemp "${TMPDIR:-/tmp}/superset-cur.XXXXXX")
    level_list "$n" >"$cur"
    counts[n]=$(wc -l <"$cur")
    f="$RATCHET/pass-L$n.txt"
    if [ ! -f "$f" ]; then
      echo "superset-probe: FAIL (L$n: ratchet file missing: $f)"; fail=1
    else
      while IFS= read -r gone; do
        echo "superset-probe: FAIL (L$n: $gone no longer passes)"; fail=1
      done < <(LC_ALL=C comm -23 "$f" "$cur")
      newc=$(LC_ALL=C comm -13 "$f" "$cur" | wc -l)
      if [ "$newc" -gt 0 ]; then
        LC_ALL=C comm -13 "$f" "$cur" | sed "s/^/superset-probe: new L$n pass: /"
        echo "superset-probe: $newc new L$n pass(es); run --update to record them"
      fi
    fi
    rm -f "$cur"
  done
  # An instrument that sees no parse pass reads nothing; it must not pass.
  if [ "${counts[1]}" -eq 0 ]; then
    echo "superset-probe: FAIL (no program passes L1: the instrument is broken)"; fail=1
  fi
  rm -f "$RES"
  [ "$fail" -eq 0 ] || return 1
  echo "superset-probe: PASS (L1 ${counts[1]}/$total, L2 ${counts[2]}/$total, L3 ${counts[3]}/$total of the go1.27.4 run corpus)"
}

do_check() {
  run_all || return 1
  check_ratchet
}

do_aggregate() {
  aggregate_all "$1" || return $?
  check_ratchet
}

do_update() {
  run_all || return 1
  mkdir -p "$RATCHET"
  for n in 1 2 3; do level_list "$n" >"$RATCHET/pass-L$n.txt"; done
  echo "superset-probe: updated $RATCHET ($(wc -l <"$RATCHET/pass-L1.txt") / $(wc -l <"$RATCHET/pass-L2.txt") / $(wc -l <"$RATCHET/pass-L3.txt") of $(wc -l <"$RES"))"
  rm -f "$RES"
}

do_triage() {
  lvl=1 top=30
  while [ $# -gt 0 ]; do
    case "$1" in
      --level) lvl=${2:-}; shift 2 || { echo "superset-triage: --level needs a value" >&2; return 2; } ;;
      --top)   top=${2:-};  shift 2 || { echo "superset-triage: --top needs a value" >&2; return 2; } ;;
      *) echo "superset-triage: unknown argument: $1" >&2; return 2 ;;
    esac
  done
  case "$lvl" in 1|2|3) ;; *) echo "superset-triage: --level must be 1, 2 or 3" >&2; return 2 ;; esac
  case "$top" in ''|*[!0-9]*) echo "superset-triage: --top must be a number" >&2; return 2 ;; esac
  run_all --triage-one "$lvl" || return 1
  rows=$(mktemp "${TMPDIR:-/tmp}/superset-rows.XXXXXX") || return 2
  awk -F'\t' '$2 != "" { n[$2]++; if (!($2 in ex)) ex[$2] = $1 }
    END { for (g in n) printf "%d\t%s\t%s\n", n[g], g, ex[g] }' "$RES" |
    LC_ALL=C sort -t "$(printf '\t')" -k1,1nr -k2,2 >"$rows"
  head -n "$top" "$rows"
  echo "superset-triage: L$lvl $(awk -F'\t' '{ s += $1 } END { print s + 0 }' "$rows") failing programs in $(wc -l <"$rows" | tr -d ' ') groups"
  rm -f "$rows" "$RES"
}

do_selftest() {
  # Scrub inherited state so the machine cannot change the verdict.
  T=$(mktemp -d "${TMPDIR:-/tmp}/superset-self.XXXXXX")
  trap 'rm -rf "$T"' EXIT
  self=${BASH_SOURCE[0]}
  mkdir -p "$T/c" "$T/r"
  printf '%s\n' 'package main' '' 'func main() { println("hi") }' >"$T/c/good.go"
  printf '%s\n' 'package main' '' 'import "fmt"' '' 'func main() { fmt.Print("hi\n") }' >"$T/c/out.go"
  printf 'hi\n' >"$T/c/out.out"
  printf '%s\n' 'package main' '' 'func main() { println("x" }' >"$T/c/bad.go"
  # ASAN_OPTIONS passes through: under --config=asan the compiler is built
  # with ASan, and .bazelrc sets detect_leaks=0 for tests. Without it the
  # compiler's leak report at exit makes every `goo -o` exit 1, and no
  # program reaches L2 (PR 419, 2026-12-01).
  run() { env -i PATH="$PATH" HOME="${HOME:-/}" TMPDIR="$T" ${GOO_RUNTIME:+GOO_RUNTIME="$GOO_RUNTIME"} \
          ${ASAN_OPTIONS:+ASAN_OPTIONS="$ASAN_OPTIONS"} SUPERSET_CORPUS="${C:-$T/c}" \
          SUPERSET_RATCHET_DIR="${R:-$T/r}" GOO_BIN="${G:-$GOO}" ${SUPERSET_BUILD_TIMEOUT:+SUPERSET_BUILD_TIMEOUT="$SUPERSET_BUILD_TIMEOUT"} ${SUPERSET_HANG_LIST:+SUPERSET_HANG_LIST="$SUPERSET_HANG_LIST"} ${SUPERSET_HANG_TIMEOUT:+SUPERSET_HANG_TIMEOUT="$SUPERSET_HANG_TIMEOUT"} bash "$ROOT/scripts/superset_probe.sh" "$@"; }
  bad=0
  expect() { # name want_rc pattern output rc
    if [ "$2" = 0 ] && [ "$5" -ne 0 ]; then echo "superset-selftest: FAIL ($1: rc=$5, want 0)"; bad=1; return; fi
    if [ "$2" != 0 ] && [ "$5" -eq 0 ]; then echo "superset-selftest: FAIL ($1: rc=0, want red)"; bad=1; return; fi
    if [ "$2" = 2 ] && [ "$5" -ne 2 ]; then echo "superset-selftest: FAIL ($1: rc=$5, want exactly 2)"; bad=1; return; fi
    if [ -n "$3" ] && ! grep -qF -- "$3" <<<"$4"; then echo "superset-selftest: FAIL ($1: output lacks '$3'): $4"; bad=1; return; fi
    echo "superset-selftest: ok ($1)"
  }
  # (a) control: update on the tiny corpus, then check is green, and bad.go passes nothing.
  o=$(run --update); rc=$?; expect "control update" 0 "updated" "$o" $rc
  if grep -qx 'bad.go' "$T/r/pass-L1.txt"; then echo "superset-selftest: FAIL (bad.go passed L1)"; bad=1; fi
  grep -qx 'good.go' "$T/r/pass-L3.txt" || { echo "superset-selftest: FAIL (good.go missing from L3 control)"; bad=1; }
  grep -qx 'out.go' "$T/r/pass-L3.txt" || { echo "superset-selftest: FAIL (out.go missing from L3 control)"; bad=1; }
  o=$(run); rc=$?; expect "control check green" 0 "superset-probe: PASS (L1 2/3, L2 2/3, L3 2/3" "$o" $rc
  # (e) the aggregate mode of the Bazel test: results come from --build-one,
  # so the action and the aggregator are proved against each other.
  mkdir -p "$T/res"
  for g in good out bad; do
    run --build-one "$T/c/$g.go" "$g.go" "$T/res/$g.go.res" "$T/res/$g.go.bin"; rc=$?
    [ "$rc" -eq 0 ] || { echo "superset-selftest: FAIL (--build-one $g.go: rc=$rc, want 0 whatever the verdict)"; bad=1; }
  done
  [ "$(cat "$T/res/bad.go.res")" = "bad.go 0 0" ] || { echo "superset-selftest: FAIL (build-one result of bad.go: $(cat "$T/res/bad.go.res"))"; bad=1; }
  o=$(run --aggregate "$T/res"); rc=$?; expect "aggregate control green" 0 "superset-probe: PASS (L1 2/3, L2 2/3, L3 2/3" "$o" $rc
  # (e1) a result that says a ratcheted program failed is red and names it.
  cp "$T/res/good.go.res" "$T/good.res.bak"; echo "good.go 0 0" >"$T/res/good.go.res"
  o=$(run --aggregate "$T/res"); rc=$?; expect "aggregate failing result red" 1 "FAIL (L1: good.go no longer passes)" "$o" $rc
  cp "$T/good.res.bak" "$T/res/good.go.res"
  # (e2) a ratchet regression is red: the ratchet lists a program that never passed.
  cp "$T/r/pass-L1.txt" "$T/r1.bak"; echo bad.go >>"$T/r/pass-L1.txt"; LC_ALL=C sort -o "$T/r/pass-L1.txt" "$T/r/pass-L1.txt"
  o=$(run --aggregate "$T/res"); rc=$?; expect "aggregate ratchet regression red" 1 "FAIL (L1: bad.go no longer passes)" "$o" $rc
  cp "$T/r1.bak" "$T/r/pass-L1.txt"
  # (e3) one result file missing is red and names the program.
  mv "$T/res/out.go.res" "$T/out.res.bak"
  o=$(run --aggregate "$T/res"); rc=$?; expect "aggregate missing result red" 1 "FAIL (out.go: result file missing)" "$o" $rc
  mv "$T/out.res.bak" "$T/res/out.go.res"
  # (e4) a compiled program that is gone is red and names the program.
  : >"$T/res/out.go.bin"
  o=$(run --aggregate "$T/res"); rc=$?; expect "aggregate missing binary red" 1 "FAIL (out.go: compiled program missing)" "$o" $rc
  run --build-one "$T/c/out.go" out.go "$T/res/out.go.res" "$T/res/out.go.bin"
  # (e4b) R16: a timeout in a build action is a failed action, not a result.
  # A fake compiler that sleeps, and a 1 s limit: the action exits non-zero,
  # names the fixture and the limit, and writes no result file.
  slow=$T/slowgoo; printf '#!/bin/sh\nsleep 5\n' >"$slow"; chmod +x "$slow"
  rm -f "$T/res/slow.go.res"
  o=$(G="$slow" SUPERSET_BUILD_TIMEOUT=1 run --build-one "$T/c/good.go" slow.go "$T/res/slow.go.res" "$T/res/slow.go.bin" 2>&1); rc=$?
  expect "build-one timeout red" 1 "slow.go timed out at L1 (limit 1 s)" "$o" $rc
  [ ! -e "$T/res/slow.go.res" ] || { echo "superset-selftest: FAIL (a timeout left a cached result file)"; bad=1; }
  # (e4c) R19: a listed program that hangs is a FAIL result, not a failed
  # action, and it is cut at the short limit while others keep the long one.
  printf 'good.go hangs in the fake compiler\n' >"$T/hang.txt"
  rm -f "$T/res/slow.go.res"
  o=$(G="$slow" SUPERSET_HANG_LIST="$T/hang.txt" SUPERSET_HANG_TIMEOUT=1 SUPERSET_BUILD_TIMEOUT=100 run --build-one "$T/c/good.go" good.go "$T/res/hang.go.res" "$T/res/hang.go.bin" 2>&1); rc=$?
  expect "listed hang exits 0" 0 "" "$o" $rc
  [ "$(cat "$T/res/hang.go.res" 2>/dev/null)" = "good.go 0 0" ] || { echo "superset-selftest: FAIL (a listed hang left result: $(cat "$T/res/hang.go.res" 2>/dev/null))"; bad=1; }
  # An unlisted program keeps R16 with the same environment.
  o=$(G="$slow" SUPERSET_HANG_LIST="$T/hang.txt" SUPERSET_HANG_TIMEOUT=1 SUPERSET_BUILD_TIMEOUT=2 run --build-one "$T/c/out.go" out.go "$T/res/x.res" "$T/res/x.bin" 2>&1); rc=$?
  expect "unlisted still red" 1 "out.go timed out at L1 (limit 2 s)" "$o" $rc
  # A listed program that is in a pass list is red and named.
  o=$(SUPERSET_HANG_LIST="$T/hang.txt" run --aggregate "$T/res" 2>&1); rc=$?
  expect "listed in a pass list red" 1 "FAIL (known-hang: good.go is listed and is in pass-L2.txt)" "$o" $rc
  # A listed program that is not in the corpus is red and named.
  printf 'gone.go stale entry\n' >"$T/hang2.txt"
  o=$(SUPERSET_HANG_LIST="$T/hang2.txt" run --aggregate "$T/res" 2>&1); rc=$?
  expect "listed but absent red" 1 "FAIL (known-hang: gone.go is not in the corpus)" "$o" $rc
  # (e5) L3 runs in the aggregate: a different expected output is red at L3 only.
  printf 'different\n' >"$T/c/out.out"
  o=$(run --aggregate "$T/res"); rc=$?; expect "aggregate L3 red" 1 "FAIL (L3: out.go no longer passes)" "$o" $rc
  printf 'hi\n' >"$T/c/out.out"
  # (e6) no result file at all is exit 2, never a green run.
  mkdir -p "$T/nores"; o=$(run --aggregate "$T/nores" 2>&1); rc=$?; expect "aggregate zero results exit 2" 2 "no result files" "$o" $rc
  # (b1) L1: ratchet lists a program with a syntax error.
  cp "$T/r/pass-L1.txt" "$T/r1.bak"; echo bad.go >>"$T/r/pass-L1.txt"; LC_ALL=C sort -o "$T/r/pass-L1.txt" "$T/r/pass-L1.txt"
  o=$(run); rc=$?; expect "L1 red" 1 "FAIL (L1: bad.go no longer passes)" "$o" $rc
  cp "$T/r1.bak" "$T/r/pass-L1.txt"
  # (b2) L3: the expected output differs, so only L3 goes red.
  printf 'different\n' >"$T/c/out.out"
  o=$(run); rc=$?; expect "L3 red" 1 "FAIL (L3: out.go no longer passes)" "$o" $rc
  if grep -qF "FAIL (L1:" <<<"$o" || grep -qF "FAIL (L2:" <<<"$o"; then echo "superset-selftest: FAIL (L3 break leaked to L1/L2)"; bad=1; fi
  printf 'hi\n' >"$T/c/out.out"
  # (b3) L2: a program that parses but does not type check.
  printf '%s\n' 'package main' '' 'func main() { var x int = "s"; _ = x }' >"$T/c/tc.go"
  echo tc.go >>"$T/r/pass-L2.txt"; LC_ALL=C sort -o "$T/r/pass-L2.txt" "$T/r/pass-L2.txt"
  o=$(run); rc=$?; expect "L2 red" 1 "FAIL (L2: tc.go no longer passes)" "$o" $rc
  rm "$T/c/tc.go"
  # (c1) empty corpus.
  mkdir -p "$T/empty"; o=$(C="$T/empty" run); rc=$?; expect "empty corpus red" 1 "holds no .go file" "$o" $rc
  # (c2) missing corpus.
  o=$(C="$T/none" run); rc=$?; expect "missing corpus red" 1 "corpus folder missing" "$o" $rc
  # (c3) a compiler that fails every program leaves no L1 pass: red, even with empty ratchets.
  mkdir -p "$T/r0"; : >"$T/r0/pass-L1.txt"; : >"$T/r0/pass-L2.txt"; : >"$T/r0/pass-L3.txt"
  o=$(R="$T/r0" G=/bin/false run); rc=$?; expect "dead compiler red" 1 "instrument is broken" "$o" $rc
  # (c4) a missing compiler.
  o=$(G="$T/nocompiler" run); rc=$?; expect "missing compiler red" 1 "compiler missing" "$o" $rc
  # (d) triage mode, with a fake compiler that prints chosen stderr.
  tg=$T/fakegoo; tc=$T/tc; mkdir -p "$tc"
  cat >"$tg" <<'FAKE'
#!/bin/sh
for a; do p=$a; done
case "$p" in
  */a1.go) printf '%s\n' 'note: first line is no diagnostic' "$p:3:5: error: undefined name 'foo' at 12" >&2; exit 1;;
  */a2.go) printf '%s\n' "$p:9:1: error: undefined name 'barbaz' at 0x1F" >&2; exit 1;;
  */b1.go) printf '%s\n' "$p:1:1: error: syntax error, unexpected 'a'" >&2; exit 1;;
  */b2.go) printf '%s\n' "$p:1:1: error: syntax error, unexpected 'b'" >&2; exit 1;;
  */c1.go) exit 139;;
esac
exit 0
FAKE
  chmod +x "$tg"
  for f in a1 a2 b1 b2 c1; do printf 'package main\n' >"$tc/$f.go"; done
  o=$(C="$tc" G="$tg" R="$T/noratchet" run --triage); rc=$?
  expect "triage exits green" 0 "superset-triage: L1 5 failing programs in 4 groups" "$o" $rc
  expect "triage merges name and position" 0 "$(printf "2\terror: undefined name '_' at N\t")" "$o" $rc
  expect "triage keeps syntax token a" 0 "$(printf "1\terror: syntax error, unexpected 'a'\t")" "$o" $rc
  expect "triage keeps syntax token b" 0 "$(printf "1\terror: syntax error, unexpected 'b'\t")" "$o" $rc
  expect "triage names exit status" 0 "$(printf "1\texit 139 (no diagnostic)\t")" "$o" $rc
  [ ! -e "$T/noratchet" ] || { echo "superset-selftest: FAIL (triage wrote the ratchet folder)"; bad=1; }
  o=$(C="$tc" G="$tg" R="$T/noratchet" run --triage --top 1); rc=$?
  expect "triage top limits rows" 0 "in 4 groups" "$o" $rc
  [ "$(grep -c "$(printf '\t')" <<<"$o")" -eq 1 ] || { echo "superset-selftest: FAIL (triage --top 1 printed other than one row)"; bad=1; }
  # (d2) control: every program passes L1.
  mkdir -p "$T/cgood"; cp "$T/c/good.go" "$T/cgood/good.go"
  o=$(C="$T/cgood" G=/bin/true run --triage); rc=$?; expect "triage control" 0 "0 failing programs" "$o" $rc
  # (d3) L3 groups by failure kind.
  cat >"$T/fake3" <<'FAKE'
#!/bin/sh
if [ "$1" = -o ]; then printf '#!/bin/sh\nexit 3\n' >"$2"; chmod +x "$2"; fi
exit 0
FAKE
  chmod +x "$T/fake3"
  o=$(C="$T/cgood" G="$T/fake3" run --triage --level 3); rc=$?
  expect "triage L3 exit kind" 0 "$(printf "1\texit 3\t")" "$o" $rc
  expect "triage L3 total" 0 "superset-triage: L3 1 failing programs in 1 groups" "$o" $rc
  [ "$bad" -eq 0 ] || { echo "superset-selftest: FAIL"; return 1; }
  echo "superset-selftest: PASS"
}

case "${1:-}" in
  "")          do_check ;;
  --update)    do_update ;;
  --aggregate) [ $# -eq 2 ] || { echo "usage: $0 --aggregate DIR" >&2; exit 2; }; do_aggregate "$2" ;;
  --self-test) do_selftest ;;
  --triage)    shift; do_triage "$@" ;;
  *) echo "usage: $0 [--update | --self-test | --aggregate DIR | --triage [--level 1|2|3] [--top N]]" >&2; exit 2 ;;
esac
