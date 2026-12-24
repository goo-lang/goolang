#!/usr/bin/env bash
# sim_far_probe.sh: package far under --sim, the simulated network
# (src/runtime/sim/sim_far.c).
#
# Usage: scripts/sim_far_probe.sh contract
#        scripts/sim_far_probe.sh --self-test
#
# contract  The model obeys the rules of the real transport.
#           tests/sim_cli/far_contract.goo is one program that shows each rule
#           that a program can see. It runs one time on NNG, and that output is
#           the reference. Then it runs under --sim on seeds 1..CONTRACT_SEEDS,
#           and stdout, stderr and the exit code must be equal each time. The
#           same holds for each act that the transport refuses with a panic.
#
# --self-test drives the comparisons with stub programs. It needs no compiler.
#
# Exit: 0 pass, 1 the gate is red (a FAIL line says why), 2 the probe's own
# tool failure (usage, a missing tool, a build that failed).
set -u
ulimit -c 0 2>/dev/null

PROBE="sim-far-probe"
if [ -n "${TEST_SRCDIR:-}" ]; then
	ROOT="$TEST_SRCDIR/${TEST_WORKSPACE:-_main}"
else
	ROOT="$(cd "$(dirname "$0")/.." && pwd)"
fi
COMPILER="${COMPILER:-$ROOT/bin/goo}"
case "$COMPILER" in /*) ;; *) COMPILER="$PWD/$COMPILER" ;; esac
case "${GOO_RUNTIME_SIM:-/}" in /*) ;; *) export GOO_RUNTIME_SIM="$PWD/$GOO_RUNTIME_SIM" ;; esac
SIMCLI="$ROOT/tests/sim_cli"
export GOOROOT="${GOOROOT:-$ROOT}"
unset GOO_SIM_PREEMPT_PPM GOO_SIM_STEP_LIMIT GOO_SIM_TIME_LIMIT_NS GOO_SIM_WORKERS

CONTRACT_SEEDS=40
CONTRACT_ROWS_MIN=26   # fewer lines than this and the reference shows too little
REFUSED_ACTS="send_invalid recv_invalid send_closed close_closed after_peer_closed"

die() { echo "$PROBE: TOOL FAILURE: $*" >&2; exit 2; }
red() { echo "$PROBE: FAIL: $*"; }

# $1 output prefix, then a command: writes PREFIX.out, PREFIX.err and PREFIX.rc.
capture() {
	local to="$1"; shift
	timeout 60 "$@" >"$to.out" 2>"$to.err" </dev/null
	echo "$?" >"$to.rc"
}

# $1 label, $2 reference prefix, $3 actual prefix: 0 when all three files agree.
same_run() {
	local part
	for part in rc out err; do
		cmp -s "$2.$part" "$3.$part" && continue
		red "$1: the $part differs from the real transport: $(diff "$2.$part" "$3.$part" | head -4 | tr '\n' '|')"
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
	echo "    ok: $label: $CONTRACT_SEEDS seeds agree with the real transport"
}

if [ "${1:-}" = "--self-test" ]; then
	SELF="$PROBE --self-test"
	W="$(mktemp -d)" || die "mktemp -d failed"
	trap 'rm -rf "$W"' EXIT
	mkdir "$W/tr"
	fails=0
	expect() { # label want-rc rc
		if [ "$3" -eq "$2" ]; then echo "    ok: $1"; else echo "$SELF: FAIL: $1 (rc $3, want $2)"; fails=$((fails + 1)); fi
	}
	stub() { printf '#!/usr/bin/env bash\n%s\n' "$2" >"$1"; chmod +x "$1"; }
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
	if [ "$fails" -ne 0 ]; then echo "$SELF: $fails check(s) failed"; exit 1; fi
	echo "$SELF: PASS"
	exit 0
fi
[ "$#" -eq 1 ] || die "usage: $0 contract | --self-test"

[ -x "$COMPILER" ] || die "compiler not found at $COMPILER"
# An ipc path has at most 107 bytes, so the directory is a short one in /tmp.
W="$(mktemp -d /tmp/goo.XXXXXX)" || die "mktemp -d failed"
trap 'rm -rf "$W"' EXIT
mkdir "$W/tr"
rc=0

build() { # output, source, then extra flags
	local out="$1" src="$2"; shift 2
	"$COMPILER" build "$@" -o "$out" "$src" >"$W/build.log" 2>&1 </dev/null && [ -x "$out" ] ||
		{ sed 's/^/    /' "$W/build.log"; die "goo build $* of $src failed"; }
}

case "$1" in
contract)
	build "$W/real" "$SIMCLI/far_contract.goo"
	build "$W/model" "$SIMCLI/far_contract.goo" --sim
	capture "$W/ref" "$W/real" "ipc://$W/s"
	[ "$(cat "$W/ref.rc")" -eq 0 ] || { cat "$W/ref.out" "$W/ref.err"; die "the reference run on the real transport failed"; }
	rows="$(wc -l <"$W/ref.out")"
	[ "$rows" -ge "$CONTRACT_ROWS_MIN" ] || die "the reference has $rows lines, want at least $CONTRACT_ROWS_MIN"
	check_contract "rules" "$W/ref" "$W/model" "ipc://$W/s" || rc=1
	for act in $REFUSED_ACTS; do
		capture "$W/ref" "$W/real" "ipc://$W/s" "$act"
		[ "$(cat "$W/ref.rc")" -eq 2 ] || die "the real transport did not refuse $act"
		check_contract "$act" "$W/ref" "$W/model" "ipc://$W/s" "$act" || rc=1
	done
	;;
*) die "unknown mode '$1'" ;;
esac

if [ "$rc" -eq 0 ]; then echo "$PROBE $1: PASS"; else echo "$PROBE $1: FAIL"; fi
exit "$rc"
