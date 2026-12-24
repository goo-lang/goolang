#!/usr/bin/env bash
# sim_deadlock_probe.sh: under --sim a real deadlock reads `deadlock`, and
# nothing else does (#549).
#
# Usage: scripts/sim_deadlock_probe.sh
#        scripts/sim_deadlock_probe.sh --self-test
#
# SHAPES. tests/sim_cli/shapes/ holds one program for each shape, and the
# prefix of its name states the verdict that every seed must give:
#   dead_   exit 10, header `verdict=deadlock`. No thread can go on. Many of
#           these wait in a `select`, which polls: the clock moves, so the
#           simulator alone never sees an empty runnable set. A dead_far_ one
#           waits in package far for a message that nobody sent.
#   live_   exit 0, header `verdict=pass`. Each one stays quiet for a while,
#           or goes quiet right after a send, so a detector that counts polls
#           and not changes stops it by mistake.
#   exit_   exit 2, header `verdict=exit`. A panic and os.Exit(2) use the
#           exit code that the runtime's detector uses in production.
#   limit_  exit 13, header `verdict=time-limit`. The time guard still works.
# Each program runs on seeds 1..SEEDS. `goo run --sim` then runs it once, and
# its replay line must give the name of the verdict.
#
# EXPECT. `--expect=deadlock` turns the verdict round for `goo run --sim` and
# `goo test --sim`: a deadlock is exit 0, a pass is exit 1, and any other
# ending keeps its own exit code (run) or fails its seed (test).
#
# --self-test drives the checks with stub programs that exit with a chosen
# code and write a chosen header. It needs no compiler.
#
# Exit: 0 pass, 1 the gate is red (a FAIL line says why), 2 the probe's own
# tool failure (usage, a missing tool, a build that failed).
set -u
ulimit -c 0 2>/dev/null

PROBE="sim-deadlock-probe"
if [ -n "${TEST_SRCDIR:-}" ]; then
	ROOT="$TEST_SRCDIR/${TEST_WORKSPACE:-_main}"
else
	ROOT="$(cd "$(dirname "$0")/.." && pwd)"
fi
COMPILER="${COMPILER:-$ROOT/bin/goo}"
# Absolute, by a prefix: the `goo test` rows change directory, and
# symlink-escape-lint refuses a resolved path.
case "$COMPILER" in /*) ;; *) COMPILER="$PWD/$COMPILER" ;; esac
case "${GOO_RUNTIME_SIM:-/}" in /*) ;; *) export GOO_RUNTIME_SIM="$PWD/$GOO_RUNTIME_SIM" ;; esac
SIMCLI="$ROOT/tests/sim_cli"
SEEDS=40
SHAPES_MIN=24   # a glob that finds fewer programs reads too little
export GOOROOT="${GOOROOT:-$ROOT}"
unset GOO_SIM_PREEMPT_PPM GOO_SIM_STEP_LIMIT GOO_SIM_TIME_LIMIT_NS GOO_SIM_WORKERS GOO_SIM_FAULTS

die() { echo "$PROBE: TOOL FAILURE: $*" >&2; exit 2; }
red() { echo "$PROBE: FAIL: $*"; }

# $1 shape name. Sets WANT_RC, WANT_LABEL (trace header), WANT_NAME (driver).
want_of() {
	case "$1" in
	dead_*)  WANT_RC=10; WANT_LABEL=deadlock;   WANT_NAME=deadlock ;;
	live_*)  WANT_RC=0;  WANT_LABEL=pass;       WANT_NAME="" ;;
	exit_*)  WANT_RC=2;  WANT_LABEL=exit;       WANT_NAME=program-exit ;;
	limit_*) WANT_RC=13; WANT_LABEL=time-limit; WANT_NAME=time-limit ;;
	*) die "the shape '$1' has no known prefix" ;;
	esac
}

# $1 binary, $2 shape, $3 seeds, $4 trace dir: 0 when every seed ends as the
# prefix says, else 1 with one FAIL line for the first wrong seed and a count.
check_seeds() {
	local bin="$1" shape="$2" n="$3" dir="$4" seed rc header label bad=0 first=""
	want_of "$shape"
	mkdir -p "$dir"
	for ((seed = 1; seed <= n; seed++)); do
		GOO_SIM_SEED="$seed" GOO_SIM_TRACE_DIR="$dir" timeout 60 "$bin" >"$dir/out" 2>"$dir/err" </dev/null
		rc=$?
		header=""; label="no-trace"
		if [ -f "$dir/$seed.trace" ]; then
			IFS= read -r header <"$dir/$seed.trace"
			[[ $header =~ \ verdict=([a-z0-9-]+)\  ]] && label="${BASH_REMATCH[1]}"
		fi
		if [ "$rc" -ne "$WANT_RC" ] || [ "$label" != "$WANT_LABEL" ]; then
			bad=$((bad + 1))
			[ -n "$first" ] || first="seed $seed: exit $rc, header verdict=$label"
		fi
		rm -f "$dir/$seed.trace"
	done
	[ "$bad" -eq 0 ] && return 0
	red "$shape: $bad of $n seeds, first $first; want exit $WANT_RC, header verdict=$WANT_LABEL"
	return 1
}

# $1 label, $2 exit code, $3 want code, $4 output file, $5 want regex ("" = no check)
check_run() {
	if [ "$2" -ne "$3" ]; then
		red "$1: exit $2, want $3: $(head -c 300 "$4" | tr '\n' '|')"
		return 1
	fi
	if [ -n "$5" ] && ! grep -Eq -- "$5" "$4"; then
		red "$1: no line matches /$5/: $(head -c 300 "$4" | tr '\n' '|')"
		return 1
	fi
	return 0
}

if [ "${1:-}" = "--self-test" ]; then
	SELF="$PROBE --self-test"
	W="$(mktemp -d)" || die "mktemp -d failed"
	trap 'rm -rf "$W"' EXIT
	fails=0
	expect() { # label want-rc rc
		if [ "$3" -eq "$2" ]; then echo "    ok: $1"; else echo "$SELF: FAIL: $1 (rc $3, want $2)"; fails=$((fails + 1)); fi
	}
	stub() { # path exit-code header-label ("" = no trace)
		{
			echo '#!/usr/bin/env bash'
			[ -z "$3" ] || echo "echo \"# goo-sim trace v1 seed=\$GOO_SIM_SEED verdict=$3 detail=x\" >\"\$GOO_SIM_TRACE_DIR/\$GOO_SIM_SEED.trace\""
			echo "exit $2"
		} >"$1"
		chmod +x "$1"
	}
	stub "$W/s_dead" 10 deadlock; stub "$W/s_time" 13 time-limit; stub "$W/s_exit" 2 exit
	stub "$W/s_pass" 0 pass; stub "$W/s_old" 10 sim-deadlock; stub "$W/s_none" 10 ""
	check_seeds "$W/s_dead" dead_x 2 "$W/t" >/dev/null; expect "a deadlock meets dead_" 0 $?
	check_seeds "$W/s_pass" live_x 2 "$W/t" >/dev/null; expect "a pass meets live_" 0 $?
	check_seeds "$W/s_exit" exit_x 2 "$W/t" >/dev/null; expect "exit 2 meets exit_" 0 $?
	check_seeds "$W/s_time" limit_x 2 "$W/t" >/dev/null; expect "a time limit meets limit_" 0 $?
	check_seeds "$W/s_time" dead_x 2 "$W/t" >/dev/null; expect "a time limit for a deadlock is red" 1 $?
	check_seeds "$W/s_exit" dead_x 2 "$W/t" >/dev/null; expect "exit 2 for a deadlock is red" 1 $?
	check_seeds "$W/s_old" dead_x 2 "$W/t" >/dev/null; expect "another header label is red" 1 $?
	check_seeds "$W/s_none" dead_x 2 "$W/t" >/dev/null; expect "no trace is red" 1 $?
	check_seeds "$W/s_dead" live_x 2 "$W/t" >/dev/null; expect "a deadlock for a live program is red" 1 $?
	check_seeds "$W/s_dead" exit_x 2 "$W/t" >/dev/null; expect "a deadlock for a panic is red" 1 $?
	echo 'goo: sim: seed 1 ended deadlock; replay: x' >"$W/o"
	check_run r 10 10 "$W/o" 'ended deadlock;' >/dev/null; expect "the named verdict is green" 0 $?
	check_run r 10 0 "$W/o" 'ended deadlock;' >/dev/null; expect "a wrong exit code is red" 1 $?
	check_run r 10 10 "$W/o" 'ended time-limit;' >/dev/null; expect "a wrong name is red" 1 $?
	if [ "$fails" -ne 0 ]; then echo "$SELF: $fails check(s) failed"; exit 1; fi
	echo "$SELF: PASS"
	exit 0
fi
[ "$#" -eq 0 ] || die "usage: $0 [--self-test]"

[ -x "$COMPILER" ] || die "compiler not found at $COMPILER"
W="$(mktemp -d)" || die "mktemp -d failed"
trap 'rm -rf "$W"' EXIT

rc=0
shapes=0
for src in "$SIMCLI"/shapes/*.goo; do
	shape="$(basename "$src" .goo)"
	shapes=$((shapes + 1))
	want_of "$shape"
	"$COMPILER" build --sim -o "$W/$shape" "$src" >"$W/build.log" 2>&1 </dev/null \
		|| { sed 's/^/    /' "$W/build.log"; die "goo build --sim of $src failed"; }
	ok=1
	check_seeds "$W/$shape" "$shape" "$SEEDS" "$W/tr" || ok=0
	"$COMPILER" run --sim --seed=3 --trace-dir="$W/run" "$src" >"$W/run.out" 2>&1 </dev/null; code=$?
	check_run "goo run --sim $shape" "$code" "$WANT_RC" "$W/run.out" \
		"${WANT_NAME:+goo: sim: seed 3 ended $WANT_NAME; replay: goo run --sim --seed=3 }" || ok=0
	if [ "$ok" -eq 1 ]; then echo "    ok: $shape: ${WANT_NAME:-pass} on $SEEDS seeds"; else rc=1; fi
done
[ "$shapes" -ge "$SHAPES_MIN" ] || die "found $shapes programs in $SIMCLI/shapes, want at least $SHAPES_MIN"

# $1 label, $2 want code, $3 want regex, then the goo arguments.
expect_row() {
	local label="$1" want="$2" re="$3" code; shift 3
	"$COMPILER" "$@" >"$W/run.out" 2>&1 </dev/null; code=$?
	if check_run "$label" "$code" "$want" "$W/run.out" "$re"; then echo "    ok: $label"; else rc=1; fi
}
expect_row "run --expect=deadlock on a deadlock" 0 'goo: sim: seed 3 ended deadlock, as expected$' \
	run --sim --seed=3 --expect=deadlock --trace-dir="$W/run" "$SIMCLI/shapes/dead_select_goroutine.goo"
expect_row "run --expect=deadlock on a pass" 1 'goo: sim: seed 3 ended pass, want deadlock; replay: goo run --sim --seed=3 .*--expect=deadlock' \
	run --sim --seed=3 --expect=deadlock --trace-dir="$W/run" "$SIMCLI/shapes/live_select_ring.goo"
expect_row "run --expect=deadlock on a panic" 2 'goo: sim: seed 3 ended program-exit, want deadlock; replay: ' \
	run --sim --seed=3 --expect=deadlock --trace-dir="$W/run" "$SIMCLI/shapes/exit_panic.goo"
expect_row "run --expect=deadlock on a time limit" 13 'goo: sim: seed 3 ended time-limit, want deadlock; replay: ' \
	run --sim --seed=3 --expect=deadlock --trace-dir="$W/run" "$SIMCLI/shapes/limit_sleep_loop.goo"
cd "$SIMCLI" || die "cannot enter $SIMCLI"
expect_row "test on a deadlock" 1 '^sim: 5 seeds: 5 deadlock$' \
	test --sim --seeds=5 --trace-dir="$W/t1" pkg_deadlock
expect_row "test --expect=deadlock on a deadlock" 0 '^sim: 5 seeds: 5 deadlock$' \
	test --sim --seeds=5 --expect=deadlock --trace-dir="$W/t2" pkg_deadlock
expect_row "test --expect=deadlock on a pass" 1 '^sim: seed 1 pass, want deadlock$' \
	test --sim --seeds=2 --expect=deadlock --trace-dir="$W/t3" pkg_pass

if [ "$rc" -eq 0 ]; then
	echo "$PROBE: PASS ($shapes shapes on $SEEDS seeds each: every deadlock reads deadlock, no live program and no exit 2 does, and --expect=deadlock turns the verdict round)"
else
	echo "$PROBE: FAIL"
fi
exit "$rc"
