# shellcheck shell=bash
# sim_probe_lib.sh: compare a simulated program with a reference run. The probes of the
# simulated network and of the simulated disk source it.
#
# The caller sets PROBE (its name in messages), ROOT (the repository), W (its temporary
# directory, with the folders tr and tr2) and CONTRACT_SEEDS. The self-test of
# sim_far_probe.sh covers these functions.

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
