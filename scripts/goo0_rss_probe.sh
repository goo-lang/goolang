#!/usr/bin/env bash
# goo0-rss-probe: ADR 0008's memory bound on the Goo-0 stage-1 compiler.
#
# Stage 1 runs once and never frees (it is built with GOO_ARC_RELEASE=0), so
# its peak resident set grows with everything it compiles. ADR 0008 bounds
# its self-compile at 200 MB. This gate builds stage1/ with bin/goo and runs
# every stage it has over stage 1's own source, each in its own process,
# measuring each run's peak RSS:
#
#   stage1 tokens F and stage1 ast F, for each stage1/*.goo
#   stage1 types stage1/*.goo (the whole package: today's largest job)
#
# Each run must exit 0 and stay at or under the budget. The figures are
# printed, so a run that grows shows in the log before it fails.
#
# --self-test proves the check can go red: a fake stage 1 that allocates
# little passes (the control), and one that allocates past the budget, one
# that exits 1, and an empty list of runs each fail.
#
# Environment: COMPILER and GOO_RUNTIME (goo_script_probe).

set -u

PROBE="goo0-rss-probe"
fail() { echo "$PROBE: FAIL ($1)"; exit 1; }

BUDGET_KB=$((200 * 1024))
W="$(mktemp -d "${TEST_TMPDIR:-/tmp}/goo0rss.XXXXXX")"
trap 'rm -rf "$W"' EXIT

# peak_kb CMD...: runs CMD with its output discarded, prints its peak RSS in
# KB and exits with CMD's status. ru_maxrss counts KB on Linux and bytes on
# macOS.
peak_kb() {
    python3 -I -c '
import resource, subprocess, sys
r = subprocess.run(sys.argv[1:], stdout=subprocess.DEVNULL)
kb = resource.getrusage(resource.RUSAGE_CHILDREN).ru_maxrss
if sys.platform == "darwin":
    kb //= 1024
print(kb)
sys.exit(r.returncode)
' "$@"
}

# check_runs BUDGET_KB MIN RUNFILE: each line of RUNFILE is one command; each
# must exit 0 with a peak RSS of at most BUDGET_KB, and at least MIN run.
check_runs() {
    local budget="$1" min="$2" runs="$3" n=0 max=0 line kb rc
    while IFS= read -r line; do
        [ -n "$line" ] || continue
        # shellcheck disable=SC2086 # each line is a command and its words
        kb="$(peak_kb $line 2> "$W/err")"
        rc=$?
        [ "$rc" -eq 0 ] || { cat "$W/err"; echo "    '$line' exited $rc"; return 1; }
        [ -n "$kb" ] || { echo "    '$line': no RSS was measured"; return 1; }
        printf '    %8d KB  %s\n' "$kb" "$line"
        if [ "$kb" -gt "$budget" ]; then
            echo "    '$line' peaked at $kb KB, over the budget of $budget KB"; return 1
        fi
        [ "$kb" -gt "$max" ] && max="$kb"
        n=$((n + 1))
    done < "$runs"
    [ "$n" -ge "$min" ] || { echo "    only $n runs measured; expected at least $min"; return 1; }
    echo "    ok: $n runs, the largest at $max KB of a $budget KB budget"
}

if [ "${1:-}" = "--self-test" ]; then
    SELF="$PROBE --self-test"
    # A fake stage 1 in Python: touches N MB of memory, then exits with RC.
    printf 'import sys\nb = bytearray(int(sys.argv[1]) * 1024 * 1024)\nfor i in range(0, len(b), 4096):\n    b[i] = 1\nsys.exit(int(sys.argv[2]))\n' > "$W/fake.py"
    fake() { printf 'python3 -I %s %s %s\n' "$W/fake.py" "$1" "$2"; }
    fake 1 0 > "$W/small"
    check_runs $((100 * 1024)) 1 "$W/small" > /dev/null \
        || { echo "$SELF: FAIL (control already red -- the harness is broken)"; exit 1; }
    echo "    ok: control: a run under the budget passes"
    fake 160 0 > "$W/big"
    if check_runs $((100 * 1024)) 1 "$W/big" > /dev/null; then
        echo "$SELF: FAIL (a run over the budget passed)"; exit 1; fi
    echo "    ok: a run over the budget fails"
    { fake 1 0; fake 1 1; } > "$W/refused"
    if check_runs $((100 * 1024)) 1 "$W/refused" > /dev/null; then
        echo "$SELF: FAIL (a run that exits 1 passed)"; exit 1; fi
    echo "    ok: a run that exits 1 fails"
    : > "$W/none"
    if check_runs $((100 * 1024)) 1 "$W/none" > /dev/null; then
        echo "$SELF: FAIL (no runs passed)"; exit 1; fi
    echo "    ok: an empty list of runs fails"
    echo "$SELF: PASS"
    exit 0
fi

: "${COMPILER:?COMPILER is not set}"
: "${GOO_RUNTIME:?GOO_RUNTIME is not set}"
command -v python3 > /dev/null 2>&1 || fail "no python3 to measure RSS with"

# Built as scripts/goo0_stage1_probe.sh builds it (ADR 0008: never frees).
GOO_ARC_RELEASE=0 "$COMPILER" -o "$W/stage1" stage1 > "$W/build.log" 2>&1 \
    || { cat "$W/build.log"; fail "the C compiler did not build stage1/"; }

: > "$W/runs"
n=0
for f in stage1/*.goo; do
    printf '%s tokens %s\n%s ast %s\n' "$W/stage1" "$f" "$W/stage1" "$f" >> "$W/runs"
    n=$((n + 2))
done
printf '%s types %s\n' "$W/stage1" "$(LC_ALL=C; printf '%s ' stage1/*.goo)" >> "$W/runs"
n=$((n + 1))

echo "  stage 1's self-compile, each stage in its own process"
check_runs "$BUDGET_KB" "$n" "$W/runs" || fail "a stage-1 run over ADR 0008's 200 MB"
echo "$PROBE: PASS"
