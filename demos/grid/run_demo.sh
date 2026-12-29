#!/usr/bin/env bash
# run_demo.sh: pass a normal test, lose a tile in the simulator, replay the
# loss, and prove the repair.
#
# Usage: demos/grid/run_demo.sh
#
# It is also the gate //tests/probes:sim_grid_demo_probe, which checks the results
# of the simulator that the README of this demo shows.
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
case "${GOO_RUNTIME:-/}" in /*) ;; *) export GOO_RUNTIME="$PWD/$GOO_RUNTIME" ;; esac
case "${GOO_RUNTIME_SIM:-/}" in /*) ;; *) export GOO_RUNTIME_SIM="$PWD/$GOO_RUNTIME_SIM" ;; esac
export GOOROOT="${GOOROOT:-$ROOT}"
PACKAGE="$ROOT/demos/grid/grid"
SEEDS=500

[ -x "$GOO" ] || { echo "run_demo: no compiler at $GOO (run make lexer first)" >&2; exit 2; }
# Not /tmp: the traces need about 1.2 GB, and /tmp is memory on many computers.
WORK="$(mktemp -d "${TEST_TMPDIR:-${TMPDIR:-/var/tmp}}/grid.XXXXXX")" || exit 2
export TMPDIR="$WORK" # goo keeps its programs there, so an interrupt leaves none
# Each run in the background is a process group, so this also ends its children.
clean() {
	local group
	for group in $(jobs -pr); do kill -- "-$group" 2>/dev/null; done
	wait
	rm -rf "$WORK"
}
trap clean EXIT
trap 'exit 1' INT TERM

# $1 is the file with the output that explains the failure.
fail() { echo "run_demo: FAIL: $2"; tail -n 40 "$1" | sed 's/^/    /'; exit 1; }

# $1 directory, $2 name, the rest: flags. The output goes to $WORK/<name>.out,
# and the traces go to $WORK/<name>.
sim_test() {
	local dir="$1" name="$2"
	shift 2
	mkdir -p "$WORK/$name"
	(cd "$dir" && exec "$GOO" test --sim --trace-dir="$WORK/$name" "$@" .) >"$WORK/$name.out" 2>&1
}

# $1 process, $2 name. Fails unless each seed of that run passes.
each_seed_passes() {
	wait "$1"
	local rc=$?
	[ "$rc" -eq 0 ] && grep -q "^sim: $SEEDS seeds: $SEEDS pass$" "$WORK/$2.out" ||
		fail "$WORK/$2.out" "exit $rc, wanted $SEEDS seeds that pass"
	echo "   $(grep "^sim: $SEEDS seeds: " "$WORK/$2.out")"
}

grep -q 'left-- // THE BUG:' "$PACKAGE/coordinator.goo" || {
	echo "run_demo: FAIL: coordinator.goo has no line with THE BUG. Undo the repair with:"
	echo "    git checkout demos/grid/grid/coordinator.goo"
	exit 1
}
cp -r "$PACKAGE" "$WORK/copy"
sed -i 's|left-- // THE BUG:.*|if state[tile] != done { left-- }|' "$WORK/copy/coordinator.goo"
diff "$PACKAGE/coordinator.goo" "$WORK/copy/coordinator.goo" >"$WORK/repair.out"
[ "$(grep -c '^>' "$WORK/repair.out")" -eq 1 ] && [ "$(grep -c '^<' "$WORK/repair.out")" -eq 1 ] ||
	fail "$WORK/repair.out" "the repair must change exactly one line of coordinator.goo"

# Steps 2, 3 and 5 do not depend on each other, so they run at the same time.
set -m
sim_test "$PACKAGE" quiet --seeds="$SEEDS" &
quiet=$!
sim_test "$PACKAGE" late --seeds="$SEEDS" --fault=late &
late=$!
sim_test "$WORK/copy" repaired --seeds="$SEEDS" --fault=late &
repaired=$!
set +m

echo "1. Run the normal test in demos/grid/grid three times"
for _ in 1 2 3; do
	(cd "$PACKAGE" && "$GOO" test .) >"$WORK/normal.out" 2>&1
	rc=$?
	[ "$rc" -eq 0 ] && grep -q '^ok$' "$WORK/normal.out" ||
		fail "$WORK/normal.out" "exit $rc, wanted a test that passes"
done
echo "   ok, ok, ok"

echo "2. Try $SEEDS schedules in the simulator, with no fault"
each_seed_passes "$quiet" quiet

echo "3. Try the same $SEEDS schedules, and let some messages come late"
wait "$late"
rc=$?
summary="$(grep "^sim: $SEEDS seeds: " "$WORK/late.out")"
[ "$rc" -eq 1 ] && [[ "$summary" =~ ^sim:\ $SEEDS\ seeds:\ [1-9][0-9]*\ pass,\ [1-9][0-9]*\ program-exit$ ]] ||
	fail "$WORK/late.out" "exit $rc, wanted some seeds that pass and some that lose a tile"
seed="$(sed -n 's/^sim: seed \([0-9]*\) program-exit$/\1/p' "$WORK/late.out" | head -n 1)"
[ -n "$seed" ] || fail "$WORK/late.out" "no line names a seed that fails"
lost="$(grep -m 1 -o 'tile [0-9]* is lost' "$WORK/late.out")" ||
	fail "$WORK/late.out" "no line names a lost tile"
echo "   $summary"
echo "   seed $seed: $lost"

echo "4. Replay seed $seed two times"
for run in a b; do
	sim_test "$PACKAGE" "$run" --seeds=1 --first-seed="$seed" --fault=late
	rc=$?
	[ "$rc" -eq 1 ] && grep -q "$lost" "$WORK/$run.out" ||
		fail "$WORK/$run.out" "exit $rc, wanted the loss of seed $seed again"
done
cmp "$WORK/a/$seed.trace" "$WORK/b/$seed.trace" >"$WORK/cmp.out" 2>&1 ||
	fail "$WORK/cmp.out" "the two traces differ"
echo "   $lost again, and the two traces are identical"

echo "5. Repair one line, and try the $SEEDS schedules with late messages again"
sed -n 's/^\([<>]\)[[:space:]]*/   \1 /p' "$WORK/repair.out"
each_seed_passes "$repaired" repaired
