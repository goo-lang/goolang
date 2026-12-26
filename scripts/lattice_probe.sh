#!/usr/bin/env bash
# lattice_probe.sh - the two implementations of bench/lattice/lattice.goo.
#
# Usage: scripts/lattice_probe.sh report
#        scripts/lattice_probe.sh sim
#        scripts/lattice_probe.sh --self-test
#
# report    the program prints the tables of bench/lattice/README.md, byte for
#           byte. bench/lattice/lattice.expected.txt is the output of the Go
#           compiler for the same file.
# sim       under --sim the goroutine version gives the log of the event loop
#           for INPUTS random inputs, on SEEDS schedules each. The schedules of
#           one input must differ, or the runs show less than they say.
#
# --self-test drives the check of the runs against made-up runs.
#
# Exit: 0 every part holds; 1 a part does not; 2 the check could not run.
#
# Environment: COMPILER (default bin/goo), GOO_RUNTIME_SIM (the simulator
# archive), as in the other sim probes.
set -uo pipefail
ulimit -c 0 2>/dev/null

SELF="lattice-probe"
if [ -n "${TEST_SRCDIR:-}" ]; then
	ROOT="$TEST_SRCDIR/${TEST_WORKSPACE:-_main}"
else
	ROOT="$(cd "$(dirname "$0")/.." && pwd)"
fi
INPUTS=10
SEEDS=2

die() { echo "$SELF: TOOL FAILURE: $*" >&2; exit 2; }
red() { echo "$SELF: FAIL: $*"; }

W="$(mktemp -d "${TMPDIR:-/tmp}/goo.XXXXXX")" || die "cannot make a directory"
trap 'rm -rf "$W"' EXIT

# A file with one line for each run: input, seed, exit code, trace hash.
# $1 the file, $2 inputs, $3 seeds: 0 when each run passed and no two schedules
# of one input are equal.
check_runs() {
	awk -v self="$SELF" -v inputs="$2" -v seeds="$3" '
		NF != 4 { printf "%s: FAIL: not a run: %s\n", self, $0; bad = 1; next }
		{ runs++ }
		$3 != 0 { printf "%s: FAIL: input %s, seed %s: exit %s\n", self, $1, $2, $3; bad = 1 }
		($1, $4) in seen { printf "%s: FAIL: input %s: two seeds gave the same schedule\n", self, $1; bad = 1 }
		{ seen[$1, $4] = 1 }
		END {
			if (runs != inputs * seeds) { printf "%s: FAIL: %d runs, want %d\n", self, runs, inputs * seeds; bad = 1 }
			exit bad
		}' "$1"
}

if [ "${1:-}" = "--self-test" ]; then
	fails=0
	expect() {
		printf '%b' "$3" >"$W/runs"
		check_runs "$W/runs" 2 2 >/dev/null
		local got=$?
		if [ "$got" = "$2" ]; then echo "    ok: $1"; else echo "$SELF --self-test: FAIL: $1: status $got, want $2"; fails=$((fails + 1)); fi
	}
	expect "good runs are green" 0 '0 1 0 a\n0 2 0 b\n1 1 0 a\n1 2 0 b\n'
	expect "a run with another log is red" 1 '0 1 0 a\n0 2 1 b\n1 1 0 a\n1 2 0 b\n'
	expect "a deadlock is red" 1 '0 1 0 a\n0 2 0 b\n1 1 10 a\n1 2 0 b\n'
	expect "a missing run is red" 1 '0 1 0 a\n0 2 0 b\n1 1 0 a\n'
	expect "one schedule for two seeds is red" 1 '0 1 0 a\n0 2 0 a\n1 1 0 a\n1 2 0 b\n'
	expect "a run with no trace is red" 1 '0 1 0 a\n0 2 0 b\n1 1 0\n1 2 0 b\n'
	expect "no runs are red" 1 ''
	if [ "$fails" -ne 0 ]; then echo "$SELF --self-test: FAIL"; exit 1; fi
	echo "$SELF --self-test: PASS"
	exit 0
fi

COMPILER="${COMPILER:-$ROOT/bin/goo}"
LATTICE="$ROOT/bench/lattice"
export GOOROOT="${GOOROOT:-$ROOT}"
# Not realpath: under a sanitizer config the compiler is a wrapper that finds its
# clang beside the link in the runfiles.
case "$COMPILER" in /*) ;; *) COMPILER="$PWD/$COMPILER" ;; esac
case "${GOO_RUNTIME_SIM:-/}" in /*) ;; *) export GOO_RUNTIME_SIM="$PWD/$GOO_RUNTIME_SIM" ;; esac
[ -x "$COMPILER" ] || die "no compiler at $COMPILER"

# The other arguments are options of `goo build`.
build() {
	"$COMPILER" build "$@" -O 2 -o "$W/lattice" "$LATTICE/lattice.goo" >"$W/build.log" 2>&1 || die "cannot build lattice.goo: $(head -c 600 "$W/build.log")"
	[ -x "$W/lattice" ] || die "no program from lattice.goo"
}

report() {
	[ -s "$LATTICE/lattice.expected.txt" ] || die "no expected output"
	build
	"$W/lattice" >"$W/out" 2>"$W/err" </dev/null
	local rc=$?
	[ "$rc" -eq 0 ] || { red "report: exit $rc: $(head -c 400 "$W/out" "$W/err" | tr '\n' '|')"; return 1; }
	cmp -s "$W/out" "$LATTICE/lattice.expected.txt" || { red "report: other output than Go:"; diff "$W/out" "$LATTICE/lattice.expected.txt" | head -6; return 1; }
	echo "    ok: report: $(wc -l <"$W/out") lines, the same as Go"
}

sim() {
	local input seed rc hash
	unset GOO_SIM_PREEMPT_PPM GOO_SIM_WORKERS GOO_SIM_FAULTS
	# A wave that runs in a loop around dead nodes needs 1.5 million steps and 27 s
	# of virtual time (input 3). The defaults are 1 million and 10 s.
	export GOO_SIM_STEP_LIMIT=5000000 GOO_SIM_TIME_LIMIT_NS=100000000000
	mkdir "$W/tr" || die "cannot make the trace directory"
	build --sim
	: >"$W/runs"
	for ((input = 0; input < INPUTS; input++)); do
		for ((seed = 1; seed <= SEEDS; seed++)); do
			: >"$W/tr/$seed.trace"
			GOO_SIM_SEED="$seed" GOO_SIM_TRACE_DIR="$W/tr" "$W/lattice" parity "$input" >"$W/out" 2>&1 </dev/null
			rc=$?
			hash="$(head -1 "$W/tr/$seed.trace" | sed -n 's/.* hash=\([0-9a-f]*\) .*/\1/p')"
			echo "$input $seed $rc $hash" >>"$W/runs"
			[ "$rc" -eq 0 ] || head -c 400 "$W/out"
		done
	done
	check_runs "$W/runs" "$INPUTS" "$SEEDS" || return 1
	echo "    ok: sim: $INPUTS inputs on $SEEDS schedules each have the log of the event loop"
}

case "${1:-}" in
report | sim) "$1" || { echo "$SELF: FAIL"; exit 1; } ;;
*) die "usage: $0 report|sim|--self-test" ;;
esac
echo "$SELF: PASS"
