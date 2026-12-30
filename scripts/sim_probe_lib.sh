#!/usr/bin/env bash
# sim_probe_lib.sh: compare a simulated program with a reference run. The probes of the
# simulated network and of the simulated disk source it. Run alone, it takes only
# --self-test.
#
# The caller sets PROBE (its name in messages), ROOT (the repository), W (its temporary
# directory, with the folders tr and tr2) and CONTRACT_SEEDS.

# When a probe sources this file, $1 is the argument of the probe, so compare $0.
if [ "${BASH_SOURCE[0]}" = "$0" ]; then
	[ "${1:-}" = "--self-test" ] || { echo "usage: $0 --self-test"; exit 2; }
	PROBE="sim-probe-lib"
	ROOT="$(cd "$(dirname "$0")/.." && pwd)"
	[ -z "${TEST_SRCDIR:-}" ] || ROOT="$TEST_SRCDIR/${TEST_WORKSPACE:-_main}"
	CONTRACT_SEEDS=40
	W="$(mktemp -d)" || exit 2
	trap 'rm -rf "$W"' EXIT
	mkdir "$W/tr" "$W/tr2"
fi

# shellcheck source=scripts/strip_asan_notice.sh
. "$ROOT/scripts/strip_asan_notice.sh" || exit 2

die() { echo "$PROBE: TOOL FAILURE: $*" >&2; exit 2; }
red() { echo "$PROBE: FAIL: $*"; }

# $1 output prefix, then a command: writes PREFIX.out, PREFIX.err and PREFIX.rc.
capture() {
	local to="$1"; shift
	timeout 60 "$@" >"$to.out" 2>"$to.err" </dev/null
	echo "$?" >"$to.rc"
	strip_asan_notice "$to.err"
}

# $1 label, $2 reference prefix, $3 actual prefix: 0 when all three files agree.
same_run() {
	local part
	for part in rc out err; do
		cmp -s "$2.$part" "$3.$part" && continue
		red "$1: the $part differs from the reference: $(diff "$2.$part" "$3.$part" | head -4 | tr '\n' '|')"
		return 1
	done
	return 0
}

# $1 label, $2 reference prefix, $3 simulated binary, then its arguments: 0 when
# every seed agrees with the reference. Prints the first seed that does not.
check_contract() {
	local label="$1" ref="$2" bin="$3" seed; shift 3
	for ((seed = 1; seed <= CONTRACT_SEEDS; seed++)); do
		GOO_SIM_SEED="$seed" GOO_SIM_TRACE_DIR="$W/tr" capture "$W/sim" "$bin" "$@"
		same_run "$label, seed $seed" "$ref" "$W/sim" || return 1
	done
	echo "    ok: $label: $CONTRACT_SEEDS seeds agree with the reference"
}

# $1 label, $2 seeds, $3 simulated binary, then its arguments: 0 when each seed writes
# one trace, two times.
check_replay() {
	local label="$1" n="$2" bin="$3" seed; shift 3
	for ((seed = 1; seed <= n; seed++)); do
		: >"$W/tr/$seed.trace"
		: >"$W/tr2/$seed.trace"
		GOO_SIM_SEED="$seed" GOO_SIM_TRACE_DIR="$W/tr" capture "$W/sim" "$bin" "$@"
		GOO_SIM_SEED="$seed" GOO_SIM_TRACE_DIR="$W/tr2" capture "$W/sim" "$bin" "$@"
		[ -s "$W/tr/$seed.trace" ] && cmp -s "$W/tr/$seed.trace" "$W/tr2/$seed.trace" && continue
		red "$label, seed $seed: two runs wrote different traces, or none"
		return 1
	done
	echo "    ok: $label: $n seeds replay byte for byte"
}

# ---- the self-test of a probe: SELF is its name in messages ----

fails=0

expect() { # label want-rc rc
	if [ "$3" -eq "$2" ]; then echo "    ok: $1"; else echo "$SELF: FAIL: $1 (rc $3, want $2)"; fails=$((fails + 1)); fi
}

stub() { printf '#!/usr/bin/env bash\n%s\n' "$2" >"$1"; chmod +x "$1"; } # file, commands

end_self_test() {
	if [ "$fails" -ne 0 ]; then echo "$SELF: $fails check(s) failed"; exit 1; fi
	echo "$SELF: PASS"
	exit 0
}

if [ "${BASH_SOURCE[0]}" = "$0" ]; then
	SELF="$PROBE --self-test"
	stub "$W/good" 'echo row; echo note >&2; exit 2'
	stub "$W/bad_out" 'echo other; echo note >&2; exit 2'
	stub "$W/bad_err" 'echo row; exit 2'
	stub "$W/bad_rc" 'echo row; echo note >&2; exit 0'
	# shellcheck disable=SC2016 # the stub expands it
	stub "$W/bad_late" 'echo row; echo note >&2; [ "$GOO_SIM_SEED" = 40 ] && exit 10; exit 2'
	capture "$W/ref" "$W/good"
	check_contract equal "$W/ref" "$W/good" >/dev/null; expect "an equal run is green" 0 $?
	check_contract out "$W/ref" "$W/bad_out" >/dev/null; expect "another stdout is red" 1 $?
	check_contract err "$W/ref" "$W/bad_err" >/dev/null; expect "another stderr is red" 1 $?
	check_contract rc "$W/ref" "$W/bad_rc" >/dev/null; expect "another exit code is red" 1 $?
	check_contract late "$W/ref" "$W/bad_late" >/dev/null; expect "a difference in the last seed is red" 1 $?
	# shellcheck disable=SC2016 # the stubs expand it
	{
		trace='printf "# goo-sim trace v1 %s\n" "$RUN" >"$GOO_SIM_TRACE_DIR/$GOO_SIM_SEED.trace"'
		stub "$W/w_good" "RUN=same; $trace"
		stub "$W/w_random" "RUN=\$\$; $trace"
		stub "$W/w_none" 'exit 0'
	}
	check_replay stub 2 "$W/w_good" >/dev/null; expect "equal traces are green" 0 $?
	check_replay stub 2 "$W/w_random" >/dev/null; expect "traces that differ are red" 1 $?
	check_replay stub 2 "$W/w_none" >/dev/null; expect "no trace is red" 1 $?
	end_self_test
fi
