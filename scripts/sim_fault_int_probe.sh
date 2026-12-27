#!/usr/bin/env bash
# sim_fault_int_probe.sh - the package testing/fault: fault.Int(low, high)
# (docs/reference/simulation.md, "Fault values").
#
# Usage: scripts/sim_fault_int_probe.sh values
#        scripts/sim_fault_int_probe.sh refuse
#        scripts/sim_fault_int_probe.sh report
#        scripts/sim_fault_int_probe.sh --self-test
#
# values   1,000 seeds of fault.Int(0, 4096) give each of 0, 1, 4095 and 4096,
#          about half of the values are one of the four, and no value is outside.
#          The same holds for short ranges, negative limits and the full range.
#          One seed gives the same values two times. low > high is a panic.
# refuse   a program or a test with the import does not compile without --sim,
#          and the error is at the import line. A package of the user with the
#          name fault is not this package.
# report   a failed seed gives the last four values, signed.
#
# --self-test drives the check of the shares against made-up output.
#
# Exit: 0 every part holds; 1 a part does not; 2 the check could not run.
#
# Environment: COMPILER (default bin/goo), GOO_RUNTIME (the archive) and
# GOO_RUNTIME_SIM (the simulator archive), as in the other probes.
set -uo pipefail
ulimit -c 0 2>/dev/null

SELF="sim-fault-int-probe"
if [ -n "${TEST_SRCDIR:-}" ]; then
	ROOT="$TEST_SRCDIR/${TEST_WORKSPACE:-_main}"
else
	ROOT="$(cd "$(dirname "$0")/.." && pwd)"
fi
SEEDS=1000

die() { echo "$SELF: TOOL FAILURE: $*" >&2; exit 2; }
red() { echo "$SELF: FAIL: $*"; }

# $1 label, $2 count, $3 lowest and $4 highest count that is correct.
in_bounds() {
	if ! [[ "$2" =~ ^[0-9]+$ ]] || [ "$2" -lt "$3" ] || [ "$2" -gt "$4" ]; then
		red "$1: count '$2', want $3 to $4"
		return 1
	fi
	echo "    ok: $1: $2"
}

if [ "${1:-}" = "--self-test" ]; then
	fails=0
	expect() { if [ "$2" = "$3" ]; then echo "    ok: $1"; else echo "$SELF --self-test: FAIL: $1: status $3, want $2"; fails=$((fails + 1)); fi; }
	(in_bounds a 500 400 600) >/dev/null; expect "a count in the bounds is green" 0 $?
	(in_bounds a 399 400 600) >/dev/null; expect "a low count is red" 1 $?
	(in_bounds a 601 400 600) >/dev/null; expect "a high count is red" 1 $?
	(in_bounds a "" 0 600) >/dev/null; expect "no count is red" 1 $?
	if [ "$fails" -ne 0 ]; then echo "$SELF --self-test: FAIL"; exit 1; fi
	echo "$SELF --self-test: PASS"
	exit 0
fi

W="$(mktemp -d "${TMPDIR:-/tmp}/goo.XXXXXX")" || die "cannot make a directory"
trap 'rm -rf "$W"' EXIT
mkdir "$W/tr" || die "cannot make the trace directory"

COMPILER="${COMPILER:-$ROOT/bin/goo}"
SIMCLI="$ROOT/tests/sim_cli"
export GOOROOT="${GOOROOT:-$ROOT}"
# shellcheck source=scripts/strip_asan_notice.sh
. "$ROOT/scripts/strip_asan_notice.sh" || exit 2
# Not realpath: under a sanitizer config the compiler is a wrapper that finds its
# clang beside the link in the runfiles.
case "$COMPILER" in /*) ;; *) COMPILER="$PWD/$COMPILER" ;; esac
case "${GOO_RUNTIME:-/}" in /*) ;; *) export GOO_RUNTIME="$PWD/$GOO_RUNTIME" ;; esac
case "${GOO_RUNTIME_SIM:-/}" in /*) ;; *) export GOO_RUNTIME_SIM="$PWD/$GOO_RUNTIME_SIM" ;; esac
[ -x "$COMPILER" ] || die "no compiler at $COMPILER"
unset GOO_SIM_STEP_LIMIT GOO_SIM_TIME_LIMIT_NS GOO_SIM_PREEMPT_PPM GOO_SIM_WORKERS GOO_SIM_FAULTS

# $1 program, $2 seed, then the arguments: the output is in $W/out, the status in
# RC, and the trace in $W/tr/<seed>.trace.
RC=0
run_seed() {
	local program="$1" seed="$2"; shift 2
	GOO_SIM_SEED="$seed" GOO_SIM_TRACE_DIR="$W/tr" "$program" "$@" >"$W/out" 2>&1 </dev/null
	RC=$?
	strip_asan_notice "$W/out"
}

said() { head -c 600 "$W/out" | tr '\n' '|'; }

# $1 label, $2 file, then regular expressions: 0 when each one matches a line.
lines_match() {
	local label="$1" file="$2" re; shift 2
	for re in "$@"; do
		grep -qE -- "$re" "$file" || { red "$label: no line matches /$re/: $(head -c 700 "$file" | tr '\n' '|')"; return 1; }
	done
	echo "    ok: $label"
}

check_shares() {
	local seed n other=0 zero=0 one=0 under=0 top=0
	for ((seed = 1; seed <= SEEDS; seed++)); do
		run_seed "$W/int" "$seed"
		[ "$RC" -eq 0 ] || { red "seed $seed: exit $RC: $(said)"; return 1; }
		n="$(cat "$W/out")"
		case "$n" in
		0) zero=$((zero + 1)) ;;
		1) one=$((one + 1)) ;;
		4095) under=$((under + 1)) ;;
		4096) top=$((top + 1)) ;;
		*)
			{ [[ "$n" =~ ^[0-9]+$ ]] && [ "$n" -lt 4096 ]; } || { red "seed $seed: value '$n'"; return 1; }
			other=$((other + 1)) ;;
		esac
		: >"$W/tr/$seed.trace"
	done
	# Each of the four is 1 in 8 of the seeds, and all four are 1 in 2.
	in_bounds "seeds with 0" "$zero" 80 180 || return 1
	in_bounds "seeds with 1" "$one" 80 180 || return 1
	in_bounds "seeds with 4095" "$under" 80 180 || return 1
	in_bounds "seeds with 4096" "$top" 80 180 || return 1
	in_bounds "seeds with a value between" "$other" 430 570 || return 1
}

# The columns of a line of `ranges`: low high atLow overLow underHigh atHigh
# edges negative.
check_ranges() {
	run_seed "$W/int" 1 ranges
	[ "$RC" -eq 0 ] || { red "ranges: exit $RC: $(said)"; return 1; }
	awk -v max=9223372036854775807 '
	function bad(what) { print "range " NR ": " what ": " $0; failed = 1 }
	function half(n) { return n >= 420 && n <= 580 }
	NF != 8 { bad("not 8 columns"); next }
	NR == 1 && !($3 == 1000 && $4 == 0 && $5 == 0 && $6 == 1000 && $7 == 1000) { bad("low == high") }
	NR == 2 && !($3 > 0 && $6 > 0 && $4 == $6 && $5 == $3 && $3 + $6 == 1000 && $7 == 1000) { bad("high == low+1") }
	NR == 3 && !($3 > 0 && $4 > 0 && $6 > 0 && $4 == $5 && $3 + $4 + $6 == 1000 && $7 == 1000) { bad("high == low+2") }
	NR == 4 && !($3 > 0 && $4 > 0 && $5 > 0 && $6 > 0 && $7 > 750 && $7 < 1000 && $8 == 1000) { bad("negative limits") }
	NR == 5 && !($3 > 0 && $4 > 0 && $5 > 0 && $6 > 0 && half($7) && half($8)) { bad("full range") }
	NR == 6 && !($3 > 0 && $4 > 0 && $6 > 0 && $7 == 1000 && $8 == 1000) { bad("at the lowest value") }
	NR == 7 && !($3 > 0 && $4 > 0 && $6 > 0 && $7 == 1000 && $8 == 0) { bad("at the highest value") }
	END { if (NR != 7) { print NR " ranges, want 7"; failed = 1 } exit failed }
	' "$W/out" || { red "ranges: $(said)"; return 1; }
	echo "    ok: ranges: short, negative and full"
}

check_repeat() {
	local first hash
	run_seed "$W/int" 7 seq
	[ "$RC" -eq 0 ] || { red "seq: exit $RC: $(said)"; return 1; }
	first="$(cat "$W/out")"
	hash="$(head -1 "$W/tr/7.trace" | grep -o ' hash=[0-9a-f]*')"
	[ -n "$hash" ] || { red "seq: no hash in the trace"; return 1; }
	run_seed "$W/int" 7 seq
	[ "$(cat "$W/out")" = "$first" ] || { red "seed 7 gave other values: $(said)"; return 1; }
	[ "$(head -1 "$W/tr/7.trace" | grep -o ' hash=[0-9a-f]*')" = "$hash" ] || { red "seed 7 gave another trace"; return 1; }
	run_seed "$W/int" 8 seq
	[ "$(cat "$W/out")" != "$first" ] || { red "seeds 7 and 8 gave the same values"; return 1; }
	echo "    ok: a seed gives its values again"
}

check_panic() {
	run_seed "$W/int" 1 bad
	[ "$RC" -eq 2 ] || { red "low > high: exit $RC, want 2: $(said)"; return 1; }
	lines_match "low > high is a panic" "$W/out" '^before$' '^panic: fault\.Int: low 5 is greater than high -4$'
}

# $1 label, $2 a regular expression for the message, then the arguments of the
# compiler: 0 when it refuses them with that message.
check_message() {
	local label="$1" message="$2"; shift 2
	if "$COMPILER" "$@" >"$W/out" 2>&1 </dev/null; then red "$label: it compiled"; return 1; fi
	lines_match "$label" "$W/out" "$message"
}

# $1 label, $2 the place of the import as a regular expression, then the
# arguments of the compiler.
check_refused() {
	local label="$1" place="$2"; shift 2
	check_message "$label" "${place}[:0-9]*: .*testing/fault needs --sim" "$@"
}

# $1 file, $2 the output that is correct, then the options of `goo run`.
check_runs() {
	local file="$1" want="$2"; shift 2
	"$COMPILER" run "$@" "$file" >"$W/out" 2>"$W/err" </dev/null || { red "$file: exit $?: $(head -c 600 "$W/err")"; return 1; }
	[ "$(cat "$W/out")" = "$want" ] || { red "$file: '$(said)', want '$want'"; return 1; }
	echo "    ok: $file: $want"
}

rc=0
case "${1:-}" in
values)
	"$COMPILER" build --sim -o "$W/int" "$SIMCLI/fault_int.goo" >"$W/out" 2>&1 || die "cannot build fault_int.goo: $(said)"
	check_shares || rc=1
	check_ranges || rc=1
	check_repeat || rc=1
	check_panic || rc=1
	;;
refuse)
	cd "$SIMCLI" || die "cannot enter $SIMCLI"
	line='fault_int\.goo:7'
	check_refused "goo build" "$line" build -o "$W/no" fault_int.goo || rc=1
	check_refused "goo run" "$line" run fault_int.goo || rc=1
	check_refused "goo test" 'fault_test\.goo:5' test pkg_fault_int || rc=1
	check_refused "an imported package" 'faultdep\.goo:4' run fault_dep/main.goo || rc=1
	check_runs fault_dep/main.goo 7 --sim "--trace-dir=$W/tr" || rc=1
	check_runs fault_user/main.goo "43 user" || rc=1
	check_runs fault_alias/main.goo "7 43 8" --sim "--trace-dir=$W/tr" || rc=1
	for main in shim_main user_main; do
		check_message "$main: two packages with the name fault" \
			"testing/fault and the package \"fault\" both have the name 'fault'" \
			run --sim "--trace-dir=$W/tr" "fault_mix/$main.goo" || rc=1
	done
	;;
report)
	cd "$SIMCLI" || die "cannot enter $SIMCLI"
	"$COMPILER" run --sim --seed=3 --trace-dir="$W/tr" fault_int.goo -- report >"$W/out" 2>"$W/err" </dev/null
	rc3=$?
	[ "$rc3" -eq 1 ] || { red "report: exit $rc3, want 1: $(head -c 600 "$W/err")"; rc=1; }
	# The last four of the six values that the program printed, in the report.
	want="$(awk 'NR > 2 { print "draw " NR ": " $0 }' "$W/out")"
	got="$(sed -nE 's/^goo: sim: step [0-9]+: fault\.Int (draw [0-9]+: -?[0-9]+)$/\1/p' "$W/err")"
	if [ "$got" != "$want" ] || ! grep -q -- ': -' <<<"$want"; then
		red "report: values '$got', want '$want' with a negative one"
		rc=1
	else
		echo "    ok: goo run gives the last four values, signed"
	fi
	lines_match "goo run counts the earlier values" "$W/err" '^goo: sim: 2 earlier values of fault\.Int are not here$' || rc=1
	"$COMPILER" run --sim --seed=3 --trace-dir="$W/tr" deadlock.goo >"$W/out" 2>&1 </dev/null
	if grep -q 'fault\.Int' "$W/out"; then red "report: a program without the package names it: $(said)"; rc=1; fi
	"$COMPILER" test --sim --seeds=40 --trace-dir="$W/tr" pkg_fault_int >"$W/out" 2>&1 </dev/null
	lines_match "goo test gives the value of a failed seed" "$W/out" \
		'^      step [0-9]+: fault\.Int draw 1: 0$' || rc=1
	;;
*) die "usage: $0 values | refuse | report | --self-test" ;;
esac

if [ "$rc" -ne 0 ]; then echo "$SELF $1: FAIL"; exit 1; fi
echo "$SELF $1: PASS"
