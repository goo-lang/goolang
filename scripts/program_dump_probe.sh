#!/usr/bin/env bash
# program-dump-probe — bin/goo --emit-ast-json (parse stage) and
# --emit-program (typed stage) over every golden fixture:
#   1. the dump is produced (exit 0) for every fixture the stage can reach;
#   2. two runs are byte-identical (determinism);
#   3. scripts/program_dump_check.py accepts the structure.
#
# A reject fixture (tests/golden/reject) may instead be REFUSED before the
# stage is reached: a non-zero exit whose stderr contains the fixture's
# .err.txt text is the golden rejection reproduced, and counts as "rejected
# as golden", not as a failure. That is the rule scripts/run_golden_reject.sh
# applies, so this probe needs no list of which rejects are parse errors.
#
# An exit of 128 or more is an abort and is always a failure. Any AST or type
# kind the walker does not handle aborts bin/goo naming the kind, so a fixture
# that reaches an unhandled kind is a red row here that names what is missing.
# That is the coverage proof for the format.
#
# Teeth (--self-test): GOO_DUMP_SELFTEST=nonce makes the walker emit a
# per-process nonce, so the determinism check MUST fail; GOO_DUMP_SELFTEST=nopos
# drops the first node's pos, so the structural check MUST fail. Both need the
# fixture to dump at all, so a dump failure is reported as such, never as
# "the nonce did not change the dump" (an abort leaves both files empty).
# GOO_DUMP_SELFTEST=badkind forces die_ast_kind on the first node emitted, so
# invariant 3 (every unhandled kind aborts by name) has an active tooth: the
# process must abort (exit >= 128) and name the kind on stderr. This also
# exercises the rc >= 128 branch below, which no other fixture ever takes.
#
# Bazel runs the gate in two parts (tools/goo_probe.bzl, goo_corpus_results):
#   --build-one STAGE FIXTURE REL OUT   dump and judge ONE fixture. STAGE is
#       "parse" or "typed". The verdict goes to OUT: a first line of PASS,
#       REJECTED or "FAIL <reason>", then up to three stderr lines. The mode
#       exits 0 whatever the verdict, and it limits each dump to
#       DUMP_TIMEOUT seconds (default 120), recorded as a FAIL.
#   --aggregate PARSE_DIR TYPED_DIR     read those results and make every check
#       of the loop: the fixture list is recomputed from the tree, a missing
#       result is a FAIL that names the fixture, no result at all is exit 2,
#       and the ARC-off and 600-deep checks run here.
# The plain run keeps the loop of run_fixtures. Both paths share dump_one.
set -u
# Under Bazel this script runs as <runfiles>/_main/tests/probes/<target>, so
# the directory of $0 is not the tree: the runfiles root is.
if [ -n "${TEST_SRCDIR:-}" ]; then cd "$TEST_SRCDIR/${TEST_WORKSPACE:-_main}" || exit 2; else cd "$(dirname "$0")/.." || exit 2; fi
GOO=${COMPILER:-./bin/goo}
CHECK="python3 scripts/program_dump_check.py"
# The fixture trees. The self-test points FIXTURE_ROOT at a tiny tree.
FIXTURE_ROOT=${DUMP_FIXTURE_ROOT:-.}
# A time limit applies only when asked for: the Bazel action sets one, the
# Make loop never had one.
LIMIT=""

# Exit 0 when $1 is a reject fixture and the stderr saved in $2 carries the
# text of its .err.txt sidecar, or the JW_MAX_DEPTH refusal: the golden
# rejection, reproduced.
golden_rejection() {
    local f=$1 err=$2 sidecar
    case "$f" in tests/golden/reject/*) ;; *) return 1 ;; esac
    # A dump nested past JW_MAX_DEPTH is refused by the writer with exit 1
    # (the parse stage stops before the checker's expression-depth limit).
    grep -qF 'nesting exceeds JW_MAX_DEPTH' "$err" && return 0
    sidecar=${f%.goo}.err.txt
    [ -s "$sidecar" ] || return 1
    grep -qF -- "$(cat "$sidecar")" "$err"
}

# dump_one FLAG PATH REL TMPDIR: dump one fixture twice and judge it. REL is
# the name of the fixture in messages and in the rejection rule. Sets VERDICT
# (pass, rejected or fail), MSG (the reason of a fail) and DETAIL (up to three
# stderr lines of a fail, indented).
dump_one() {
    local flag=$1 path=$2 rel=$3 tmp=$4 rc
    local a="$tmp/a.json" b="$tmp/b.json"
    VERDICT=fail MSG="" DETAIL=""
    $LIMIT "$GOO" "$flag" -o /dev/null "$path" > "$a" 2> "$tmp/err"
    rc=$?
    if [ "$rc" -ge 128 ]; then
        MSG="exit $rc, aborted"; DETAIL=$(sed 's/^/        /' "$tmp/err" | head -3)
        return
    fi
    if [ "$rc" -eq 124 ] && [ -n "$LIMIT" ]; then
        MSG="exit 124, timeout"
        return
    fi
    if [ "$rc" -ne 0 ]; then
        if golden_rejection "$rel" "$tmp/err"; then VERDICT=rejected; return; fi
        MSG="exit $rc"; DETAIL=$(sed 's/^/        /' "$tmp/err" | head -3)
        return
    fi
    $LIMIT "$GOO" "$flag" -o /dev/null "$path" > "$b" 2>/dev/null
    rc=$?
    if [ "$rc" -eq 124 ] && [ -n "$LIMIT" ]; then
        MSG="exit 124, timeout"
        return
    fi
    if ! cmp -s "$a" "$b"; then MSG="two runs differ"; return; fi
    # The checker has the same limit as the compiler: a hang here would hang
    # a build action, which has no test timeout (ruling R16).
    $LIMIT $CHECK "$a" > "$tmp/chk" 2>&1
    rc=$?
    if [ "$rc" -eq 124 ] && [ -n "$LIMIT" ]; then MSG="checker timeout"; return; fi
    if [ "$rc" -ne 0 ]; then MSG=$(head -1 "$tmp/chk"); return; fi
    VERDICT=pass
}

run_fixtures() {
    # $1 = stage flag; fixture paths on stdin, one per line
    local flag=$1 fails=0 n=0 rejected=0 tmp
    tmp=$(mktemp -d)
    while IFS= read -r f; do
        [ -z "$f" ] && continue
        n=$((n+1))
        dump_one "$flag" "$FIXTURE_ROOT/$f" "$f" "$tmp"
        case "$VERDICT" in
            rejected) rejected=$((rejected+1)) ;;
            fail)
                echo "  FAIL  $f ($flag: $MSG)"
                [ -n "$DETAIL" ] && printf '%s\n' "$DETAIL"
                fails=$((fails+1)) ;;
        esac
    done
    rm -rf "$tmp"
    if [ "$n" -eq 0 ]; then echo "  FAIL  $flag: no fixtures found"; return 1; fi
    echo "  $flag: $n fixtures, $rejected rejected as golden, $fails failed"
    return $((fails > 0))
}

# stage_flag STAGE: the bin/goo flag of a stage name.
stage_flag() {
    case "$1" in
        parse) echo --emit-ast-json ;;
        typed) echo --emit-program ;;
        *) echo "program-dump-probe: unknown stage '$1' (want parse or typed)" >&2; return 2 ;;
    esac
}

# build_one STAGE PATH REL OUT: the Bazel action. It never fails on a verdict:
# a failed fixture is a FAIL result, and the test turns it red.
build_one() {
    local stage=$1 path=$2 rel=$3 out=$4 flag tmp
    flag=$(stage_flag "$stage") || return 2
    LIMIT="timeout ${DUMP_TIMEOUT:-120}"
    tmp=$(mktemp -d) || return 2
    dump_one "$flag" "$path" "$rel" "$tmp"
    rm -rf "$tmp"
    # A timeout is not a verdict. Bazel does not cache a failed action, so a
    # slow runner is tried again, and a cached FAIL result cannot pin a
    # timeout (ruling R16). The message names the fixture and the limit.
    if [ "$MSG" = "exit 124, timeout" ] || [ "$MSG" = "checker timeout" ]; then
        echo "program-dump-probe --build-one: $rel timed out at the $stage stage (limit ${DUMP_TIMEOUT:-120} s)" >&2
        return 1
    fi
    mkdir -p "$(dirname "$out")"
    case "$VERDICT" in
        pass) echo PASS > "$out" ;;
        rejected) echo REJECTED > "$out" ;;
        *) { echo "FAIL $MSG"; [ -n "$DETAIL" ] && printf '%s\n' "$DETAIL"; } > "$out" ;;
    esac
    return 0
}

# aggregate_stage FLAG DIR: judge the result files of one stage. The fixture
# list is on stdin and comes from the tree, not from the results, so an action
# that Bazel never ran is a missing result and not a smaller corpus.
aggregate_stage() {
    local flag=$1 dir=$2 fails=0 n=0 rejected=0 res first
    while IFS= read -r f; do
        [ -z "$f" ] && continue
        n=$((n+1))
        res="$dir/$f.res"
        if [ ! -s "$res" ]; then
            echo "  FAIL  $f ($flag: result file missing)"; fails=$((fails+1)); continue
        fi
        first=$(head -n 1 "$res")
        case "$first" in
            PASS) ;;
            REJECTED) rejected=$((rejected+1)) ;;
            FAIL*)
                echo "  FAIL  $f ($flag: ${first#FAIL })"
                tail -n +2 "$res"
                fails=$((fails+1)) ;;
            *) echo "  FAIL  $f ($flag: malformed result file)"; fails=$((fails+1)) ;;
        esac
    done
    if [ "$n" -eq 0 ]; then echo "  FAIL  $flag: no fixtures found"; return 1; fi
    echo "  $flag: $n fixtures, $rejected rejected as golden, $fails failed"
    return $((fails > 0))
}

# The lists are relative to FIXTURE_ROOT, so a fixture has one name in a FAIL
# line, in the rejection rule and in a result file path.
parse_fixtures() {
    (cd "$FIXTURE_ROOT" && ls examples/*.expected.txt | sed 's/\.expected\.txt$/.goo/'
     ls tests/golden/reject/*.goo)
}
typed_fixtures() { (cd "$FIXTURE_ROOT" && ls examples/*.expected.txt | sed 's/\.expected\.txt$/.goo/'); }

extra_checks() {
    local ok=1
    # The ARC kill switch (GOO_ARC_RELEASE=0) is a documented valid typed-stage
    # configuration: goo.c never calls release_plan_analyze under it, so every
    # file's "plan" is null instead of the list emit_plan otherwise writes
    # (format spec, "The release plan"). Neither run_fixtures call above sets
    # this -- both dump with ARC on -- so a checker regression on a null
    # typed-stage plan would stay dormant until someone diffs an ARC-off dump
    # by hand. One fixture exercises the path; the point is coverage, not a
    # second full sweep.
    arc_off_fixture=examples/erru_catch_probe.goo
    arc_off_tmp=$(mktemp)
    if ! GOO_ARC_RELEASE=0 "$GOO" --emit-program -o /dev/null "$arc_off_fixture" > "$arc_off_tmp" 2>/dev/null; then
        echo "  FAIL  $arc_off_fixture (--emit-program under GOO_ARC_RELEASE=0: dump failed)"; ok=0
    elif ! $CHECK "$arc_off_tmp" >/dev/null 2>&1; then
        echo "  FAIL  $arc_off_fixture (--emit-program under GOO_ARC_RELEASE=0: checker refused a null plan)"; ok=0
    else
        echo "  --emit-program (GOO_ARC_RELEASE=0): $arc_off_fixture accepted, plan: null"
    fi
    rm -f "$arc_off_tmp"

    # Nesting past JW_MAX_DEPTH (512): a left-associative chain of 600 binary
    # additions nests 600 JSON objects. The writer must refuse it with a
    # diagnostic and exit 1. An abort (exit 134) is a failure, never a pass.
    deep_tmp=$(mktemp -d)
    deep_src="$deep_tmp/deep.goo"
    {
        printf 'package main\n\nfunc main() {\n    x := 1'
        for i in $(seq 600); do printf '+1'; done
        printf '\n    _ = x\n}\n'
    } > "$deep_src"
    "$GOO" --emit-ast-json -o /dev/null "$deep_src" > "$deep_tmp/out" 2> "$deep_tmp/err"
    deep_rc=$?
    if [ "$deep_rc" -ne 1 ]; then
        echo "  FAIL  600-deep chain (--emit-ast-json: exit $deep_rc, want 1)"; sed 's/^/        /' "$deep_tmp/err" | head -3; ok=0
    elif ! grep -qF 'nesting exceeds JW_MAX_DEPTH' "$deep_tmp/err"; then
        echo "  FAIL  600-deep chain (stderr lacks 'nesting exceeds JW_MAX_DEPTH')"; sed 's/^/        /' "$deep_tmp/err" | head -3; ok=0
    else
        echo "  --emit-ast-json: 600-deep chain refused with exit 1"
    fi
    rm -rf "$deep_tmp"

    # The direction of a channel: three types with one element are three entries of the
    # type table. A channel with both directions has no "direction" field.
    chan_tmp=$(mktemp -d)
    printf 'package main\n\nfunc main() {\n\tboth := make(chan int)\n\tvar send chan<- int = both\n\tvar receive <-chan int = both\n\t_, _ = send, receive\n}\n' > "$chan_tmp/chan.goo"
    chan_want='None CHANNEL_RECEIVE_ONLY CHANNEL_SEND_ONLY'
    for chan_flag in --emit-ast-json --emit-program; do
        if ! "$GOO" "$chan_flag" -o /dev/null "$chan_tmp/chan.goo" > "$chan_tmp/out" 2> "$chan_tmp/err"; then
            echo "  FAIL  channel directions ($chan_flag: dump failed)"; sed 's/^/        /' "$chan_tmp/err" | head -3; ok=0
            continue
        fi
        chan_got=$(python3 -c '
import json, sys

def walk(value):
    if isinstance(value, dict):
        if value.get("kind") in ("CHANNEL", "CHAN_TYPE"):
            yield str(value.get("direction"))
        value = list(value.values())
    if isinstance(value, list):
        for item in value:
            yield from walk(item)

with open(sys.argv[1]) as f:
    dump = json.load(f)
part = dump["types"] if sys.argv[2] == "--emit-program" else dump
print(*sorted(walk(part), key=lambda d: (d != "None", d)))
' "$chan_tmp/out" "$chan_flag")
        if [ "$chan_got" = "$chan_want" ]; then
            echo "  $chan_flag: each channel direction is in the dump"
        else
            echo "  FAIL  channel directions ($chan_flag: got '$chan_got', want '$chan_want')"; ok=0
        fi
    done
    rm -rf "$chan_tmp"

    [ $ok = 1 ]
}

# aggregate_main PARSE_DIR TYPED_DIR: every check of the loop, from results.
aggregate_main() {
    local pdir=$1 tdir=$2 ok=1 d
    for d in "$pdir" "$tdir"; do
        # No result at all means the actions did not run: a harness error,
        # not a verdict (it must never read as a corpus of zero failures).
        if [ ! -d "$d" ] || [ -z "$(find -L "$d" -name '*.res' -print -quit)" ]; then
            echo "program-dump-probe: no result files under $d" >&2; return 2
        fi
    done
    echo "=== program-dump-probe: dump every fixture at both stages (from results) ==="
    parse_fixtures | aggregate_stage --emit-ast-json "$pdir" || ok=0
    typed_fixtures | aggregate_stage --emit-program "$tdir" || ok=0
    extra_checks || ok=0
    if [ $ok = 1 ]; then echo "program-dump-probe: PASS"; else echo "program-dump-probe: FAIL"; return 1; fi
}

case "${1:-}" in
    --build-one)
        [ $# -eq 5 ] || { echo "usage: $0 --build-one STAGE PATH REL OUT" >&2; exit 2; }
        build_one "$2" "$3" "$4" "$5"; exit $? ;;
    --aggregate)
        [ $# -eq 3 ] || { echo "usage: $0 --aggregate PARSE_DIR TYPED_DIR" >&2; exit 2; }
        aggregate_main "$2" "$3"; exit $? ;;
esac

if [ "${1:-}" = "--self-test" ]; then
    f=examples/erru_catch_probe.goo
    tmp=$(mktemp -d)
    for i in 1 2; do
        if ! GOO_DUMP_SELFTEST=nonce "$GOO" --emit-ast-json -o /dev/null "$f" > "$tmp/$i" 2> "$tmp/err"; then
            echo "program-dump-probe --self-test: FAIL (dump of $f failed: $(head -1 "$tmp/err"))"; exit 1
        fi
    done
    if cmp -s "$tmp/1" "$tmp/2"; then echo "program-dump-probe --self-test: FAIL (nonce did not change the dump)"; exit 1; fi
    if ! GOO_DUMP_SELFTEST=nopos "$GOO" --emit-ast-json -o /dev/null "$f" > "$tmp/3" 2> "$tmp/err"; then
        echo "program-dump-probe --self-test: FAIL (dump of $f failed: $(head -1 "$tmp/err"))"; exit 1
    fi
    if $CHECK "$tmp/3" >/dev/null 2>&1; then echo "program-dump-probe --self-test: FAIL (checker accepted a node without pos)"; exit 1; fi
    # Third tooth (fix round 1, finding 2): nonce and nopos above both run
    # against --emit-ast-json, the PARSE stage, which carries no type ids at
    # all -- nothing proved that a TYPED-stage node missing its type id is
    # actually refused. notype drops exactly one ordinary (non-callee)
    # IDENTIFIER/BINARY_EXPR node's "type" field; the checker must reject it.
    if ! GOO_DUMP_SELFTEST=notype "$GOO" --emit-program -o /dev/null "$f" > "$tmp/4" 2> "$tmp/err"; then
        echo "program-dump-probe --self-test: FAIL (dump of $f under notype failed: $(head -1 "$tmp/err"))"; exit 1
    fi
    if $CHECK "$tmp/4" >/dev/null 2>&1; then echo "program-dump-probe --self-test: FAIL (checker accepted a typed-stage node without a type id)"; exit 1; fi
    # Aggregate teeth: the aggregating mode that the Bazel test runs.
    # Results come from build_one over a tiny tree, so the action and the
    # aggregator are proved against each other. A subshell keeps the fixture
    # root and the globals of one case out of the next.
    fx="$tmp/fx"; res="$tmp/res"
    mkdir -p "$fx/examples" "$fx/tests/golden/reject" "$res/parse" "$res/typed"
    printf 'package main\n\nfunc main() {}\n' > "$fx/examples/ok.goo"
    printf 'package main\n\nfunc main() { println("x" }\n' > "$fx/examples/bad.goo"
    printf 'package main\n\nfunc main() {}\n' > "$fx/tests/golden/reject/rej.goo"
    : > "$fx/examples/ok.expected.txt"; : > "$fx/examples/bad.expected.txt"
    # agg_case NAME WANT_RC PATTERN [PARSE_DIR TYPED_DIR]
    agg_case() {
        local name=$1 want=$2 pat=$3 out rc
        out=$( (DUMP_FIXTURE_ROOT="$fx" aggregate_main "${4:-$res/parse}" "${5:-$res/typed}") 2>&1 ); rc=$?
        if [ "$rc" -ne "$want" ]; then echo "program-dump-probe --self-test: FAIL (aggregate $name: exit $rc, want $want): $out"; return 1; fi
        if [ -n "$pat" ] && ! grep -qF -- "$pat" <<<"$out"; then echo "program-dump-probe --self-test: FAIL (aggregate $name: output lacks '$pat'): $out"; return 1; fi
        return 0
    }
    FIXTURE_ROOT="$fx"
    for af in examples/ok.goo tests/golden/reject/rej.goo; do
        build_one parse "$fx/$af" "$af" "$res/parse/$af.res"
    done
    build_one typed "$fx/examples/ok.goo" examples/ok.goo "$res/typed/examples/ok.goo.res"
    # The bad fixture is judged by the action: a FAIL result, and exit 0.
    build_one parse "$fx/examples/bad.goo" examples/bad.goo "$res/parse/examples/bad.goo.res" \
        || { echo "program-dump-probe --self-test: FAIL (build_one exited non-zero on a failing fixture)"; exit 1; }
    head -n 1 "$res/parse/examples/bad.goo.res" | grep -q '^FAIL' \
        || { echo "program-dump-probe --self-test: FAIL (a failing fixture left no FAIL result)"; exit 1; }
    # typed result of bad.goo is a copy of its FAIL, so only the parse stage differs
    build_one typed "$fx/examples/bad.goo" examples/bad.goo "$res/typed/examples/bad.goo.res"
    # R16: a timeout is a failed action that names the fixture and the limit,
    # and it leaves no result file. A fake compiler sleeps; the limit is 1 s.
    printf '#!/bin/sh\nsleep 5\n' > "$tmp/slowgoo"; chmod +x "$tmp/slowgoo"
    slow_out=$( (GOO="$tmp/slowgoo" DUMP_TIMEOUT=1 build_one parse "$fx/examples/ok.goo" examples/slow.goo "$res/parse/examples/slow.goo.res") 2>&1 ); slow_rc=$?
    if [ "$slow_rc" -eq 0 ]; then echo "program-dump-probe --self-test: FAIL (a timeout exited 0)"; exit 1; fi
    grep -qF 'examples/slow.goo timed out at the parse stage (limit 1 s)' <<<"$slow_out" \
        || { echo "program-dump-probe --self-test: FAIL (timeout message lacks the fixture and the limit): $slow_out"; exit 1; }
    [ ! -e "$res/parse/examples/slow.goo.res" ] || { echo "program-dump-probe --self-test: FAIL (a timeout left a result file)"; exit 1; }
    # The checker has the limit too: a hung checker fails the action.
    printf '#!/bin/sh\nsleep 5\n' > "$tmp/slowchk"; chmod +x "$tmp/slowchk"
    chk_out=$( (CHECK="$tmp/slowchk" DUMP_TIMEOUT=1 build_one parse "$fx/examples/ok.goo" examples/slowchk.goo "$res/parse/examples/slowchk.goo.res") 2>&1 ); chk_rc=$?
    if [ "$chk_rc" -eq 0 ]; then echo "program-dump-probe --self-test: FAIL (a checker timeout exited 0)"; exit 1; fi
    grep -qF 'examples/slowchk.goo timed out' <<<"$chk_out" \
        || { echo "program-dump-probe --self-test: FAIL (checker timeout message lacks the fixture): $chk_out"; exit 1; }
    [ ! -e "$res/parse/examples/slowchk.goo.res" ] || { echo "program-dump-probe --self-test: FAIL (a checker timeout left a result file)"; exit 1; }
    # (a) one failing result is red and names the fixture
    agg_case "failing result" 1 "FAIL  examples/bad.goo" || exit 1
    # (b) control: replace the failing fixture's results with passes: green
    cp "$res/parse/examples/ok.goo.res" "$res/parse/examples/bad.goo.res"
    cp "$res/typed/examples/ok.goo.res" "$res/typed/examples/bad.goo.res"
    agg_case "control" 0 "program-dump-probe: PASS" || exit 1
    # (c) one missing result is red and names the fixture
    rm "$res/parse/tests/golden/reject/rej.goo.res"
    agg_case "missing result" 1 "FAIL  tests/golden/reject/rej.goo (--emit-ast-json: result file missing)" || exit 1
    # (d) zero results is a harness error, exit 2, never a green run
    mkdir -p "$tmp/none/p" "$tmp/none/t"
    agg_case "zero results" 2 "no result files" "$tmp/none/p" "$tmp/none/t" || exit 1
    FIXTURE_ROOT=.; LIMIT=""
    # Fourth tooth (invariant 3): badkind forces die_ast_kind on the first
    # node, which must abort (exit >= 128) and name the kind on stderr. The
    # regression this guards is a `case AST_X: break;` added to quiet a real
    # abort on some future fixture, which would drop the node silently and
    # leave the process exiting 0 -- so both checks below matter, not just
    # the exit status.
    GOO_DUMP_SELFTEST=badkind "$GOO" --emit-ast-json -o /dev/null "$f" > "$tmp/5" 2> "$tmp/err5"
    rc=$?
    if [ "$rc" -lt 128 ]; then echo "program-dump-probe --self-test: FAIL (badkind exited $rc, not an abort)"; exit 1; fi
    grep -q "program-dump: unsupported AST node kind" "$tmp/err5" || { echo "program-dump-probe --self-test: FAIL (badkind did not name the kind on stderr)"; exit 1; }
    rm -rf "$tmp"
    echo "program-dump-probe --self-test: PASS (nonce breaks determinism, missing pos is refused, missing type id is refused, badkind aborts with a synthetic out-of-range kind)"
    exit 0
fi

ok=1
echo "=== program-dump-probe: dump every fixture at both stages ==="
parse_fixtures | run_fixtures --emit-ast-json || ok=0
typed_fixtures | run_fixtures --emit-program || ok=0
extra_checks || ok=0

if [ $ok = 1 ]; then echo "program-dump-probe: PASS"; else echo "program-dump-probe: FAIL"; exit 1; fi
