#!/usr/bin/env bash
# run_demo.sh: find a rare deadlock, replay it, and prove the repair.
#
# Usage: demos/replay/run_demo.sh
#
# It is also the gate //tests/probes:sim_replay_demo_probe, so the README of
# this demo cannot claim more than the compiler does.
#
# Exit: 0 each step gave its result, 1 a step did not, 2 a tool is missing.
set -uo pipefail

# Under Bazel the runfiles root is the tree.
if [ -n "${TEST_SRCDIR:-}" ]; then
	ROOT="$TEST_SRCDIR/${TEST_WORKSPACE:-_main}"
else
	ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
fi
GOO="${COMPILER:-$ROOT/bin/goo}"
case "$GOO" in /*) ;; *) GOO="$PWD/$GOO" ;; esac
case "${GOO_RUNTIME_SIM:-/}" in /*) ;; *) export GOO_RUNTIME_SIM="$PWD/$GOO_RUNTIME_SIM" ;; esac
export GOOROOT="${GOOROOT:-$ROOT}"
DEMO="$ROOT/demos/replay"
SEEDS=500

[ -x "$GOO" ] || { echo "run_demo: no compiler at $GOO (run make lexer first)" >&2; exit 2; }
WORK="$(mktemp -d)" || exit 2
trap 'rm -rf "$WORK"' EXIT

fail() { echo "run_demo: FAIL: $*"; sed 's/^/    /' "$WORK/out"; exit 1; }

# $1 directory, $2 trace directory, the rest: flags. The output goes to $WORK/out.
sim_test() {
	local dir="$1" traces="$2"
	shift 2
	mkdir -p "$traces"
	(cd "$dir" && "$GOO" test --sim --trace-dir="$traces" "$@" .) >"$WORK/out" 2>&1
}

echo "1. Try $SEEDS schedules of the test in demos/replay/bank"
sim_test "$DEMO/bank" "$WORK/search" --seeds="$SEEDS"
rc=$?
summary="$(grep "^sim: $SEEDS seeds: " "$WORK/out")"
[ "$rc" -eq 1 ] && [[ "$summary" =~ ^sim:\ $SEEDS\ seeds:\ [1-9][0-9]*\ pass,\ [1-9][0-9]*\ deadlock$ ]] ||
	fail "exit $rc, wanted some seeds that pass and some that deadlock"
echo "   $summary"
seed="$(sed -n 's/^sim: seed \([0-9]*\) deadlock$/\1/p' "$WORK/out" | head -n 1)"
[ -n "$seed" ] || fail "no line names a seed that deadlocks"

echo "2. Replay seed $seed two times"
for run in a b; do
	sim_test "$DEMO/bank" "$WORK/$run" --seeds=1 --first-seed="$seed"
	rc=$?
	[ "$rc" -eq 1 ] && grep -q "^sim: seed $seed deadlock$" "$WORK/out" ||
		fail "exit $rc, wanted the deadlock of seed $seed again"
done
cmp "$WORK/a/$seed.trace" "$WORK/b/$seed.trace" || fail "the two traces differ"
echo "   the same deadlock, and the two traces are identical"

echo "3. Try the same $SEEDS schedules of the repaired code in demos/replay/fixed"
sim_test "$DEMO/fixed" "$WORK/fixed" --seeds="$SEEDS"
rc=$?
[ "$rc" -eq 0 ] && grep -q "^sim: $SEEDS seeds: $SEEDS pass$" "$WORK/out" ||
	fail "exit $rc, wanted $SEEDS seeds that pass"
echo "   $(grep "^sim: $SEEDS seeds: " "$WORK/out")"
