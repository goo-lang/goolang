#!/usr/bin/env bash
# family_parity.sh: the verdict-parity check of one gate family (spec 6.3).
#
# Usage: tools/family_parity.sh <family> [--bazel-only [--only GATE,GATE...]]
#        tools/family_parity.sh --self-test
#
# --bazel-only is the red-control runner for after the Make recipes are
# deleted (spec 6.3). It never calls make and never searches for callers.
# For each migrated row it requires the row's Bazel target GREEN on the plain
# tree, then RED under the row's red control, and the family's other targets
# GREEN under that control. The tree is restored after each row. CI runs it for
# every family (tools/family_ci.py, the `family parity` jobs of bazel.yml), so
# a red control that stops turning its target red fails a check there.
#
# --only checks these gates and no others. They must have a red control. The rest of
# the family stays among the targets that must be GREEN under each control, so the
# pieces of a family together prove the same as one run of all of it.
#
# parity.sh proves that a Make gate has a Bazel target with a matching NAME.
# That does not prove the target checks the same thing. For each migrated gate
# of the family (tools/families.tsv) this script proves:
#   1. the Make gate and the Bazel target are both GREEN on this tree;
#   2. with the gate's own red control applied, both are RED, and every other
#      migrated target of the family stays GREEN (the control is specific);
#   3. no script, workflow or test calls `make <gate>`, so deleting the recipe
#      breaks no caller (Review Focus 1).
# The full mode needs the Make recipe, so it applies only to a gate whose recipe
# still exists. After a recipe is deleted, use --bazel-only. The output goes in
# the PR body. The check is EXECUTED, never committed: a
# committed verdict is a claim about a past tree.
#
# Rows whose bazel_target or red_control is `-` are not migrated. They are
# SKIPPED and named. A skipped row never counts as a pass.
#
# Red controls (tools/teeth/<family>/): a `.patch` or `.diff` file is applied
# with `git apply` and reverted with `git apply -R`. Any other file is a
# script, run as `<script> apply <gate>` and `<script> revert <gate>`.
#
# The "other targets stay green" check reads Bazel only, even in the full mode:
# a control could turn a Make gate of the same family red without notice.
# That check is ONE `bazel test --keep_going` call for all the other targets, and
# it reads the verdict of each target from a build event file (testSummary
# events), never from the console text or the exit status of the call. A target
# with no event has no verdict: it is a FAIL that names it.
#
# Exit status of each producer is checked BEFORE the verdicts are compared:
#   make:  0 green, 2 red (a recipe failed), anything else is a crash.
#   bazel: 0 green, 3 red (a test failed),   anything else is a crash.
# Two crashed producers would otherwise compare equal.
#
# Environment (the self-test uses these; the defaults are the real tools):
#   FP_ROOT        repository root                  (default: this script's parent)
#   FAMILIES_TSV   the gate table                   (default: $FP_ROOT/tools/families.tsv)
#   FP_BAZEL_FLAGS extra flags for every bazel test (CI: --config=ci ...)
#   FP_MAKE        the make command                 (default: make)
#   FP_BAZEL       the bazel command                (default: tools/bazel_local.sh)
#   FP_CALLER_DIRS directories that may call make   (default: scripts tools tests .github)
# Exit: 0 every migrated gate agrees, 1 a gate disagrees, 2 the tool failed
# or the family has no migrated gate.
set -uo pipefail

# A hook that exports GIT_DIR would point `git apply` at another repository.
unset GIT_DIR GIT_WORK_TREE

BAZEL_ONLY=0
ONLY=""
FP_FLAG=""
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
SELF="$HERE/$(basename "${BASH_SOURCE[0]}")"

# ---------------------------------------------------------------------------
# Verdicts. Echo green, red or crash.
# ---------------------------------------------------------------------------
verdict_make()  { case "$1" in 0) echo green ;; 2) echo red ;; *) echo crash ;; esac; }
verdict_bazel() { case "$1" in 0) echo green ;; 3) echo red ;; *) echo crash ;; esac; }

# The producers run with their output in a log, so a crash can show its tail.
# The exit status is the status of the command itself, never of a pipe.
run_make() {  # $1 gate; sets RC
    "$FP_MAKE" "$1" >"$LOGDIR/make.log" 2>&1
    RC=$?
}
run_bazel() {  # $1 target, rest = extra flags; sets RC
    local target="$1"
    shift
    # shellcheck disable=SC2086  # FP_BAZEL_FLAGS is a word list
    "$FP_BAZEL" test ${FP_BAZEL_FLAGS:-} "$@" "$target" >"$LOGDIR/bazel.log" 2>&1
    RC=$?
}

# run_bazel_others TARGET...: ONE `bazel test --keep_going` call for every
# target, with a build event file. The exit status of the call is NOT read: the
# verdict of each target comes from the events (others_verdicts). A red target
# must not stop the run, so --keep_going.
run_bazel_others() {
    rm -f "$LOGDIR/bep.json"
    # shellcheck disable=SC2086  # FP_BAZEL_FLAGS is a word list
    "$FP_BAZEL" test ${FP_BAZEL_FLAGS:-} --keep_going \
        "--build_event_json_file=$LOGDIR/bep.json" "$@" >"$LOGDIR/bazel.log" 2>&1
    RC=$?
}

# others_verdicts TARGET...: read $LOGDIR/bep.json and print "<target> <verdict>"
# for each target. The verdict is green (every test PASSED), red (a test FAILED,
# TIMEOUT or FLAKY), crash (a test did not build, or has an unknown status) or
# none (no testSummary event: a missing file, an empty file, or a target that
# the run never reached). A test_suite is read through the testSuiteExpansions
# of the event file. A crash outranks red, and none outranks both.
others_verdicts() {
    python3 -I - "$LOGDIR/bep.json" "$@" <<'PY'
import json, sys

def norm(label):
    return label.lstrip("@")

status = {}   # label -> list of overallStatus
suites = {}   # suite label -> list of test labels
try:
    with open(sys.argv[1]) as f:
        for line in f:
            line = line.strip()
            if not line:
                continue
            ev = json.loads(line)
            ts = ev.get("id", {}).get("testSummary")
            if ts is not None:
                status.setdefault(norm(ts["label"]), []).append(
                    ev.get("testSummary", {}).get("overallStatus", "NO_STATUS"))
            for exp in ev.get("expanded", {}).get("testSuiteExpansions", []):
                suites[norm(exp["suiteLabel"])] = [norm(t) for t in exp.get("testLabels", [])]
except (OSError, ValueError):
    pass  # an unreadable file gives no verdict for any target

RED = {"FAILED", "TIMEOUT", "FLAKY", "REMOTE_FAILURE"}

def leaves(label, seen=()):
    if label in seen:
        return []
    if label in suites:
        out = []
        for t in suites[label]:
            out += leaves(t, seen + (label,))
        return out
    return [label]

def verdict(target):
    sts = []
    members = leaves(norm(target))
    for m in members:
        if m not in status:
            return "none"
        sts += status[m]
    if not sts:
        return "none"
    if all(x == "PASSED" for x in sts):
        return "green"
    if any(x not in RED and x != "PASSED" for x in sts):
        return "crash"
    return "red"

for t in sys.argv[2:]:
    print("%s %s" % (t, verdict(t)))
PY
}

APPLIED_CONTROL=""
APPLIED_GATE=""

apply_control() {  # $1 control path (relative to FP_ROOT), $2 gate
    local path="$FP_ROOT/$1"
    [ -r "$path" ] || { echo "family_parity: cannot read the red control $1" >&2; return 1; }
    case "$path" in
        *.patch | *.diff) git apply "$path" 2>"$LOGDIR/control.log" ;;
        *) bash "$path" apply "$2" >"$LOGDIR/control.log" 2>&1 ;;
    esac || { sed 's/^/    /' "$LOGDIR/control.log" >&2; return 1; }
    APPLIED_CONTROL="$1"
    APPLIED_GATE="$2"
}

revert_control() {
    [ -n "$APPLIED_CONTROL" ] || return 0
    local path="$FP_ROOT/$APPLIED_CONTROL" rc=0
    case "$path" in
        *.patch | *.diff) git apply -R "$path" 2>"$LOGDIR/control.log" || rc=$? ;;
        *) bash "$path" revert "$APPLIED_GATE" >"$LOGDIR/control.log" 2>&1 || rc=$? ;;
    esac
    if [ "$rc" -ne 0 ]; then
        echo "family_parity: CANNOT REVERT $APPLIED_CONTROL; the tree still holds the defect" >&2
        sed 's/^/    /' "$LOGDIR/control.log" >&2
        return 1
    fi
    APPLIED_CONTROL=""
    APPLIED_GATE=""
}

# Lines that call `make <gate>` in a script, workflow or test. A comment line
# is not a caller. The gate name must end at a word boundary, so `make g1` is
# not a call to `g1-extra`.
find_callers() {  # $1 gate; prints file:line for each caller
    local dir gate_re
    gate_re="$(printf '%s' "$1" | sed 's/[][\.*^$/]/\\&/g')"
    for dir in $FP_CALLER_DIRS; do
        [ -d "$FP_ROOT/$dir" ] || continue
        # -I skips binaries. The family table and this script name gates as data.
        (cd "$FP_ROOT" && grep -rInE --exclude='families.tsv' --exclude='family_parity.sh' \
            "(^|[^[:alnum:]_-])make[[:space:]]([^#]*[[:space:]])?${gate_re}([[:space:];&|\"')]|\$)" "$dir" 2>/dev/null) |
            grep -vE '^[^:]+:[0-9]+:[[:space:]]*#' || true
    done
}

# ---------------------------------------------------------------------------
# One family.
# ---------------------------------------------------------------------------
check_family() {  # $1 family
    local family="$1" line gate fam target control
    local rows=() migrated_gates=() migrated_targets=()
    local pass=0 fail=0 skip=0

    if [ ! -r "$FAMILIES_TSV" ]; then
        echo "family_parity: TOOL FAILURE cannot read $FAMILIES_TSV" >&2
        return 2
    fi
    while IFS= read -r line; do
        rows+=("$line")
    done < <(awk -F'\t' -v f="$family" '$1 != "gate" && $2 == f' "$FAMILIES_TSV")

    if [ "${#rows[@]}" -eq 0 ]; then
        echo "family_parity: TOOL FAILURE family '$family' has no gate in $FAMILIES_TSV" >&2
        return 2
    fi

    for line in "${rows[@]}"; do
        IFS=$'\t' read -r gate fam target control <<<"$line"
        if [ -z "$gate" ] || [ -z "$target" ] || [ -z "$control" ]; then
            echo "family_parity: TOOL FAILURE malformed row (need 4 columns): $line" >&2
            return 2
        fi
        if [ "$target" != "-" ] && [ "$control" != "-" ]; then
            migrated_gates+=("$gate")
            migrated_targets+=("$target")
        fi
    done

    if [ "${#migrated_gates[@]}" -eq 0 ]; then
        echo "family_parity: TOOL FAILURE family '$family' has no migrated gate (every row is skipped)" >&2
        return 2
    fi

    if [ -n "$ONLY" ]; then
        local wanted
        for wanted in ${ONLY//,/ }; do
            if [[ " ${migrated_gates[*]} " != *" $wanted "* ]]; then
                echo "family_parity: TOOL FAILURE --only $wanted: family '$family' has no such gate with a red control" >&2
                return 2
            fi
        done
    fi

    LOGDIR="$(mktemp -d)"
    trap 'revert_control; rm -rf "$LOGDIR"' EXIT
    cd "$FP_ROOT" || return 2

    for line in "${rows[@]}"; do
        IFS=$'\t' read -r gate fam target control <<<"$line"
        [[ -z "$ONLY" || ",$ONLY," == *",$gate,"* ]] || continue
        if [ "$target" = "-" ] || [ "$control" = "-" ]; then
            echo "SKIP $gate: not migrated (bazel_target=$target red_control=$control); this is not a pass"
            skip=$((skip + 1))
            continue
        fi
        if check_gate "$gate" "$target" "$control" migrated_gates migrated_targets; then
            pass=$((pass + 1))
        else
            fail=$((fail + 1))
        fi
    done

    revert_control || return 2
    echo "family_parity: family=$family pass=$pass fail=$fail skipped=$skip"
    [ "$fail" -eq 0 ]
}

# check_gate_bazel_only: the same arguments as check_gate. Plain green, then red
# under the control, then every other target of the family green.
check_gate_bazel_only() {
    local gate="$1" target="$2" control="$3"
    local -n _bgates="$4" _btargets="$5"
    local bv i msg=""

    run_bazel "$target"; bv="$(verdict_bazel "$RC")"
    if [ "$bv" != green ]; then
        echo "FAIL $gate: not green on the plain tree (bazel=$bv)"
        return 1
    fi
    if ! apply_control "$control" "$gate"; then
        echo "FAIL $gate: cannot apply the red control $control"
        return 1
    fi
    run_bazel "$target" --nocache_test_results; bv="$(verdict_bazel "$RC")"
    if [ "$bv" != red ]; then
        revert_control || return 1
        echo "FAIL $gate: not red under $control (bazel=$bv; a crash is not red)"
        return 1
    fi
    # The others, in ONE bazel call (not one call for each target). A target
    # with no event is a FAIL that names it: it has no verdict, so it cannot
    # be green.
    local others=() other_gates=() out_line
    for i in "${!_bgates[@]}"; do
        [ "${_bgates[$i]}" = "$gate" ] && continue
        others+=("${_btargets[$i]}")
        other_gates+=("${_bgates[$i]}")
    done
    if [ "${#others[@]}" -gt 0 ]; then
        run_bazel_others "${others[@]}"
        local verdicts
        verdicts="$(others_verdicts "${others[@]}")" || {
            revert_control
            echo "FAIL $gate: cannot read the build event file"
            return 1
        }
        for i in "${!others[@]}"; do
            out_line="$(grep -F -- "${others[$i]} " <<<"$verdicts" | tail -n 1)"
            bv="${out_line##* }"
            [ -n "$out_line" ] || bv=none
            [ "$bv" = green ] || msg="$msg ${other_gates[$i]}(bazel=$bv)"
        done
    fi
    revert_control || return 1
    if [ -n "$msg" ]; then
        echo "FAIL $gate: the control $control also changed the verdict of:$msg"
        return 1
    fi
    echo "PASS $gate: bazel plain=green; control bazel=red; others green"
}

# Prints one line for the gate. Returns 0 when both producers agree.
check_gate() {  # gate target control gates-array-name targets-array-name
    local gate="$1" target="$2" control="$3"
    local -n _gates="$4" _targets="$5"
    local mv bv i other_target other_gate msg callers

    if [ "$BAZEL_ONLY" -eq 1 ]; then
        check_gate_bazel_only "$@"
        return
    fi

    # 1. Both green on the plain tree. --nocache_test_results: the verdict
    # must be about this tree, never a stored PASS.
    run_make "$gate";  mv="$(verdict_make "$RC")"
    run_bazel "$target" --nocache_test_results; bv="$(verdict_bazel "$RC")"
    if [ "$mv" != green ] || [ "$bv" != green ]; then
        echo "FAIL $gate: not green on the plain tree (make=$mv bazel=$bv)"
        return 1
    fi

    # 2. Red under the gate's own control.
    if ! apply_control "$control" "$gate"; then
        echo "FAIL $gate: cannot apply the red control $control"
        return 1
    fi
    run_make "$gate";  mv="$(verdict_make "$RC")"
    run_bazel "$target" --nocache_test_results; bv="$(verdict_bazel "$RC")"
    if [ "$mv" != red ] || [ "$bv" != red ]; then
        revert_control || return 1
        echo "FAIL $gate: not red under $control (make=$mv bazel=$bv; red needs both red, a crash is not red)"
        return 1
    fi

    # The control must not turn another gate of the family red.
    msg=""
    for i in "${!_gates[@]}"; do
        other_gate="${_gates[$i]}"
        other_target="${_targets[$i]}"
        [ "$other_gate" = "$gate" ] && continue
        run_bazel "$other_target"; bv="$(verdict_bazel "$RC")"
        [ "$bv" = green ] || msg="$msg $other_gate(bazel=$bv)"
    done
    revert_control || return 1
    if [ -n "$msg" ]; then
        echo "FAIL $gate: the control $control also changed the verdict of:$msg"
        return 1
    fi

    # 3. No caller of `make <gate>` outside the Makefile.
    callers="$(find_callers "$gate")"
    if [ -n "$callers" ]; then
        echo "FAIL $gate: verdicts agree (plain green/green, control red/red), but deleting the recipe breaks a caller of 'make $gate':"
        printf '%s\n' "$callers" | sed 's/^/    /'
        return 1
    fi

    echo "PASS $gate: plain make=green bazel=green; control make=red bazel=red; others green; no caller of 'make $gate'"
    return 0
}

# ---------------------------------------------------------------------------
# --self-test: stub make and bazel on a scrubbed PATH.
# ---------------------------------------------------------------------------
self_test() {
    local rc=0 out status
    # Global: the EXIT trap runs after this function returns. The name holds a gate
    # name on purpose: a step that edits a gate name in a path then fails each time,
    # not only when mktemp gives such a name (that removed #780 from the merge queue).
    S="$(mktemp -d -t g1.XXXXXXXXXX)"
    trap 'rm -rf "$S"' EXIT
    export PATH=/usr/bin:/bin
    echo "=== family_parity --self-test ==="

    # write_control GATE: the red control of one gate. It records its name in w/applied.
    write_control() {
        cat >"$S/w/tools/teeth/fam/$1.sh" <<CTL
#!/bin/bash
case "\$1" in
    apply) echo $1 >"$S/w/applied" ;;
    revert) echo none >"$S/w/applied" ;;
esac
CTL
        chmod +x "$S/w/tools/teeth/fam/$1.sh"
    }

    # new_world: a scratch repository with three rows: g1 and g2 migrated, g3 not.
    new_world() {
        rm -rf "${S:?}/w"
        mkdir -p "$S/w/tools/teeth/fam" "$S/w/scripts" "$S/w/tests" "$S/w/.github"
        printf 'none\n' >"$S/w/applied"
        : >"$S/w/make.red"; : >"$S/w/bazel.red"; : >"$S/w/make.crash"; : >"$S/w/bazel.crash"
        : >"$S/w/bazel.noevent"; : >"$S/w/bazel.suite"; : >"$S/w/calls"
        printf 'ok\n' >"$S/w/tools/x.txt"
        printf 'gate\tfamily\tbazel_target\tred_control\n' >"$S/w/tools/families.tsv"
        printf 'g1\tfam\t//t:g1\ttools/teeth/fam/g1.sh\n' >>"$S/w/tools/families.tsv"
        printf 'g2\tfam\t//t:g2\ttools/teeth/fam/g2.sh\n' >>"$S/w/tools/families.tsv"
        printf 'g3\tfam\t-\t-\n' >>"$S/w/tools/families.tsv"
        printf 'h1\tother\t-\t-\n' >>"$S/w/tools/families.tsv"
        write_control g1
        write_control g2
        # The stubs read the scenario tables. "<applied> <gate>" on a line.
        cat >"$S/make" <<STUB
#!/bin/bash
a="\$(cat "$S/w/applied")"
grep -qx "\$a \$1" "$S/w/make.crash" && exit 127
grep -qx "\$a \$1" "$S/w/make.red" && exit 2
grep -q BROKEN "$S/w/tools/x.txt" && [ "\$1" = g1 ] && exit 2
exit 0
STUB
        # The stub takes every target on the command line. With
        # --build_event_json_file it writes one testSummary event for each
        # target (the shape of a real Build Event Protocol file). Tables, one
        # "<applied> <target>" line each unless noted:
        #   bazel.red      the target is FAILED, exit 3
        #   bazel.crash    the target is FAILED_TO_BUILD, exit 1
        #   bazel.noevent  the target gets no event
        #   bazel.suite    "<target>": a test_suite of two tests
        # Each call is logged as "keep_going=<0|1> <targets>" in w/calls.
        cat >"$S/bazel" <<'STUB'
#!/bin/bash
W=@S@/w
[ "$1" = test ] || exit 9
shift
bep=""; keep=0; targets=()
for arg in "$@"; do
    case "$arg" in
        --build_event_json_file=*) bep="${arg#*=}" ;;
        --keep_going) keep=1 ;;
        --*) ;;
        *) targets+=("$arg") ;;
    esac
done
echo "keep_going=$keep ${targets[*]}" >>"$W/calls"
a="$(cat "$W/applied")"
[ -z "$bep" ] || : >"$bep"
rc=0
summary() {  # label status
    [ -n "$bep" ] || return 0
    printf '{"id":{"testSummary":{"label":"%s"}},"testSummary":{"overallStatus":"%s"}}\n' "$1" "$2" >>"$bep"
}
for full in "${targets[@]}"; do
    t="${full##*:}"
    st=PASSED
    grep -qx "$a $t" "$W/bazel.red" && st=FAILED
    grep -q BROKEN "$W/tools/x.txt" && [ "$t" = g1 ] && st=FAILED
    grep -qx "$a $t" "$W/bazel.crash" && st=FAILED_TO_BUILD
    case "$st" in
        FAILED_TO_BUILD) rc=1 ;;
        FAILED) [ "$rc" -eq 1 ] || rc=3 ;;
    esac
    grep -qx "$a $t" "$W/bazel.noevent" && continue
    if grep -qx "$t" "$W/bazel.suite"; then
        [ -z "$bep" ] || printf '{"id":{"pattern":{"pattern":["%s"]}},"expanded":{"testSuiteExpansions":[{"suiteLabel":"%s","testLabels":["%s__a","%s__b"]}]}}\n' "$full" "$full" "$full" "$full" >>"$bep"
        summary "${full}__a" PASSED
        summary "${full}__b" "$st"
        continue
    fi
    summary "$full" "$st"
done
exit "$rc"
STUB
        sed -i "s|@S@|$S|g" "$S/bazel"
        chmod +x "$S/make" "$S/bazel"
    }

    # run_case NAME FAMILY WANT_EXIT PATTERN...  (every PATTERN must appear in the output)
    run_case() {
        local name="$1" family="$2" want="$3" pat
        shift 3
        out="$(FP_ROOT="$S/w" FAMILIES_TSV="$S/w/tools/families.tsv" FP_MAKE="$S/make" \
            FP_BAZEL="$S/bazel" bash "$SELF" "$family" $FP_FLAG 2>&1)"
        status=$?
        if [ "$status" -ne "$want" ]; then
            echo "  CASE FAILED: $name: exit $status, wanted $want"
            printf '%s\n' "$out" | sed 's/^/      /'
            rc=1
            return
        fi
        for pat in "$@"; do
            if ! grep -qE -- "$pat" <<<"$out"; then
                echo "  CASE FAILED: $name: output lacks /$pat/"
                printf '%s\n' "$out" | sed 's/^/      /'
                rc=1
                return
            fi
        done
        if [ "$(cat "$S/w/applied")" != none ]; then
            echo "  CASE FAILED: $name: a control is still applied after the run"
            rc=1
            return
        fi
        echo "  ok: $name"
    }

    new_world
    printf 'g1 g1\ng2 g2\n' >"$S/w/make.red"
    printf 'g1 g1\ng2 g2\n' >"$S/w/bazel.red"
    run_case "both green plain, both red under control -> PASS" fam 0 \
        'PASS g1' 'PASS g2' 'SKIP g3: not migrated' 'pass=2 fail=0 skipped=1'

    new_world
    printf 'g1 g1\ng2 g2\n' >"$S/w/make.red"
    printf 'g2 g2\n' >"$S/w/bazel.red"
    run_case "bazel stays green under the control -> FAIL" fam 1 \
        'FAIL g1: not red under .*make=red bazel=green' 'PASS g2'

    new_world
    printf 'g1 g1\ng2 g2\n' >"$S/w/make.red"
    printf 'g1 g1\ng1 g2\ng2 g2\n' >"$S/w/bazel.red"
    run_case "a control turns another gate red -> FAIL naming both" fam 1 \
        'FAIL g1: .*also changed.*g2'

    new_world
    printf 'g1 g1\ng2 g2\n' >"$S/w/make.crash"
    printf 'g1 g1\ng2 g2\n' >"$S/w/bazel.crash"
    run_case "both producers crash under the control -> FAIL, never equal" fam 1 \
        'FAIL g1: not red under .*make=crash bazel=crash' 'fail=2'

    new_world
    printf 'none g2\n' >"$S/w/bazel.red"
    run_case "bazel red on the plain tree -> FAIL" fam 1 \
        'FAIL g2: not green on the plain tree \(make=green bazel=red\)'

    new_world
    run_case "an unknown family is empty -> exit 2" nosuch 2 'no gate'

    new_world
    run_case "a family with every row skipped -> exit 2" other 2 'no migrated gate'

    new_world
    printf 'g1 g1\ng2 g2\n' >"$S/w/make.red"
    printf 'g1 g1\ng2 g2\n' >"$S/w/bazel.red"
    printf '#!/bin/bash\nmake g1\n' >"$S/w/scripts/ci.sh"
    run_case "a script calls make g1 -> FAIL naming the file" fam 1 \
        'FAIL g1: .*deleting the recipe breaks a caller' 'scripts/ci.sh:2'

    new_world
    printf 'g1 g1\ng2 g2\n' >"$S/w/make.red"
    printf 'g1 g1\ng2 g2\n' >"$S/w/bazel.red"
    printf '# run make g1 by hand\nmake g1-extra\nmake g10\n' >"$S/w/scripts/notes.sh"
    run_case "a comment and a longer gate name are not callers -> PASS" fam 0 \
        'PASS g1' 'pass=2'

    new_world
    printf 'gate\tfamily\tbazel_target\tred_control\ng1\tfam\t//t:g1\ttools/teeth/fam/g1.patch\n' \
        >"$S/w/tools/families.tsv"
    cat >"$S/w/tools/teeth/fam/g1.patch" <<'PATCH'
--- a/tools/x.txt
+++ b/tools/x.txt
@@ -1 +1 @@
-ok
+BROKEN
PATCH
    run_case "a patch control is applied and reverted" fam 0 'PASS g1'
    if [ "$(cat "$S/w/tools/x.txt")" != ok ]; then
        echo "  CASE FAILED: the patch control was not reverted"
        rc=1
    fi

    # --bazel-only: make is a stub that always crashes, so any call to it
    # would show. No caller check either: a caller of make g1 is not an error.
    FP_FLAG="--bazel-only"
    printf '#!/bin/bash\nexit 127\n' >"$S/make"; chmod +x "$S/make"

    new_world
    printf '#!/bin/bash\nexit 127\n' >"$S/make"; chmod +x "$S/make"
    printf 'g1 g1\ng2 g2\n' >"$S/w/bazel.red"
    printf '#!/bin/bash\nmake g1\n' >"$S/w/scripts/ci.sh"
    run_case "bazel-only: red under each control, make never called -> PASS" fam 0 \
        'PASS g1: bazel plain=green' 'PASS g2' 'pass=2 fail=0 skipped=1'

    new_world
    printf '#!/bin/bash\nexit 127\n' >"$S/make"; chmod +x "$S/make"
    printf 'g2 g2\n' >"$S/w/bazel.red"
    run_case "bazel-only: a control that leaves bazel green -> FAIL (a dead control)" fam 1 \
        'FAIL g1: not red under .*bazel=green' 'PASS g2'

    new_world
    printf '#!/bin/bash\nexit 127\n' >"$S/make"; chmod +x "$S/make"
    printf 'g1 g1\ng1 g2\ng2 g2\n' >"$S/w/bazel.red"
    run_case "bazel-only: a control turns another target red -> FAIL naming both" fam 1 \
        'FAIL g1: .*also changed.*g2'

    new_world
    printf '#!/bin/bash\nexit 127\n' >"$S/make"; chmod +x "$S/make"
    printf 'g1 g1\ng2 g2\n' >"$S/w/bazel.crash"
    run_case "bazel-only: a crashing bazel is not red -> FAIL" fam 1 \
        'FAIL g1: not red under .*bazel=crash' 'fail=2'

    new_world
    printf '#!/bin/bash\nexit 127\n' >"$S/make"; chmod +x "$S/make"
    printf 'none g2\n' >"$S/w/bazel.red"
    run_case "bazel-only: red on the plain tree -> FAIL" fam 1 \
        'FAIL g2: not green on the plain tree \(bazel=red\)'

    # The "others green" step is ONE bazel call for all the other targets,
    # and each verdict comes from the build event file, not from the console.
    new_world
    printf '#!/bin/bash\nexit 127\n' >"$S/make"; chmod +x "$S/make"
    printf 'g1 g1\ng2 g2\ng5 g5\n' >"$S/w/bazel.red"
    printf 'g5\tfam\t//t:g5\ttools/teeth/fam/g5.sh\n' >>"$S/w/tools/families.tsv"
    write_control g5
    run_case "bazel-only: the others are one --keep_going call for each gate -> PASS" fam 0 \
        'pass=3 fail=0 skipped=1'
    if [ "$(grep -c '^keep_going=1 ' "$S/w/calls")" -ne 3 ] ||
        [ "$(grep -c '^keep_going=1 //t:g[125] //t:g[125]$' "$S/w/calls")" -ne 3 ]; then
        echo "  CASE FAILED: the others are not one batched call for each gate"
        sed 's/^/      /' "$S/w/calls"
        rc=1
    fi

    new_world
    printf '#!/bin/bash\nexit 127\n' >"$S/make"; chmod +x "$S/make"
    printf 'g1 g1\ng2 g2\n' >"$S/w/bazel.red"
    printf 'g1 g2\n' >"$S/w/bazel.noevent"
    run_case "bazel-only: another target with no event -> FAIL naming it" fam 1 \
        'FAIL g1: .*also changed.*g2\(bazel=none\)' 'PASS g2'

    new_world
    printf '#!/bin/bash\nexit 127\n' >"$S/make"; chmod +x "$S/make"
    printf 'g1 g1\ng2 g2\n' >"$S/w/bazel.red"
    printf 'g1 g2\n' >"$S/w/bazel.crash"
    run_case "bazel-only: another target that fails to build is not green -> FAIL naming it" fam 1 \
        'FAIL g1: .*also changed.*g2\(bazel=crash\)'

    new_world
    printf '#!/bin/bash\nexit 127\n' >"$S/make"; chmod +x "$S/make"
    printf 'g1 g1\ng2 g2\n' >"$S/w/bazel.red"
    printf 'g1 g2\n' >>"$S/w/bazel.red"
    printf 'g2\n' >"$S/w/bazel.suite"
    run_case "bazel-only: a red test inside another test_suite -> FAIL naming the suite" fam 1 \
        'FAIL g1: .*also changed.*g2\(bazel=red\)'

    new_world
    printf '#!/bin/bash\nexit 127\n' >"$S/make"; chmod +x "$S/make"
    printf 'g1 g1\ng2 g2\n' >"$S/w/bazel.red"
    printf 'g2\n' >"$S/w/bazel.suite"
    run_case "bazel-only: a green test_suite is green -> PASS" fam 0 'pass=2 fail=0'

    new_world
    run_case "bazel-only: an empty family -> exit 2" nosuch 2 'no gate'

    # --only: a piece of a family. The gates of the other pieces are still among the others.
    FP_FLAG="--bazel-only --only g2"
    new_world
    printf 'g1 g1\ng2 g2\n' >"$S/w/bazel.red"
    run_case "only: the other gates of the family are not checked -> PASS" fam 0 \
        'PASS g2' 'pass=1 fail=0 skipped=0'
    if [ "$(cat "$S/w/calls")" != "$(printf 'keep_going=0 //t:g2\nkeep_going=0 //t:g2\nkeep_going=1 //t:g1')" ]; then
        echo "  CASE FAILED: only: the calls of bazel are not g2, g2 and then g1 as the other gate:"
        sed 's/^/      /' "$S/w/calls"
        rc=1
    fi

    new_world
    printf 'g2 g1\ng2 g2\n' >"$S/w/bazel.red"
    run_case "only: a control turns a gate of another piece red -> FAIL naming it" fam 1 \
        'FAIL g2: .*also changed.*g1\(bazel=red\)'

    FP_FLAG="--bazel-only --only g1,nosuch"
    new_world
    printf 'g1 g1\ng2 g2\n' >"$S/w/bazel.red"
    run_case "only: a gate that the family does not have -> exit 2" fam 2 'nosuch'

    FP_FLAG="--bazel-only --only g1,g3"
    new_world
    run_case "only: a gate with no red control -> exit 2" fam 2 'g3'

    FP_FLAG="--only g1"
    new_world
    run_case "only: not without --bazel-only -> exit 2" fam 2 'usage'
    FP_FLAG=""

    echo
    if [ "$rc" -eq 0 ]; then
        echo "family_parity --self-test: TEETH CONFIRMED"
    else
        echo "family_parity --self-test: TEETH MISSING"
    fi
    return "$rc"
}

if [ "${1:-}" = "--self-test" ]; then
    self_test
    exit $?
fi

if [ "$#" -eq 4 ] && [ "$2" = "--bazel-only" ] && [ "$3" = "--only" ] && [ -n "$4" ]; then
    ONLY="$4"
    set -- "$1" "$2"
fi
if [ "$#" -eq 2 ] && [ "$2" = "--bazel-only" ]; then
    BAZEL_ONLY=1
    set -- "$1"
fi
if [ "$#" -ne 1 ] || [ -z "$1" ]; then
    echo "usage: family_parity.sh <family> [--bazel-only [--only GATE,...]] | --self-test" >&2
    exit 2
fi

FP_ROOT="${FP_ROOT:-$(cd "$HERE/.." && pwd)}"
FAMILIES_TSV="${FAMILIES_TSV:-$FP_ROOT/tools/families.tsv}"
FP_MAKE="${FP_MAKE:-make}"
FP_BAZEL="${FP_BAZEL:-$FP_ROOT/tools/bazel_local.sh}"
FP_CALLER_DIRS="${FP_CALLER_DIRS:-scripts tools tests .github}"

check_family "$1"
