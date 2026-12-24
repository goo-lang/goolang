#!/usr/bin/env bash
# sim_far_probe.sh: package far under --sim, the simulated network
# (src/runtime/sim/sim_far.c).
#
# Usage: scripts/sim_far_probe.sh contract
#        scripts/sim_far_probe.sh world
#        scripts/sim_far_probe.sh report
#        scripts/sim_far_probe.sh --self-test
#
# contract  The model obeys the rules of the real transport.
#           tests/sim_cli/far_contract.goo is one program that shows each rule
#           that a program can see. It runs one time on NNG, and that output is
#           the reference. Then it runs under --sim on seeds 1..CONTRACT_SEEDS,
#           and stdout, stderr and the exit code must be equal each time. The
#           same holds for each act that the transport refuses with a panic.
#
# world     lanes.RunFar gives the serial result, bit for bit, for worlds of 1, 2
#           and 4 ranks on many seeds, and it never hangs. Before PR #623 its
#           teardown lost a message in about 1 of 6,000 real runs (issue #621).
#           Here the first seeds find that. The control patch of this gate puts
#           the old teardown back. The first seeds also run a second time, and
#           the two traces must be equal.
#
# report    `goo run --sim` and `goo test --sim` name the messages that a close
#           lost, and the socket that waits for them. A deadlock with no socket
#           says nothing about the network.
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
unset GOO_SIM_PREEMPT_PPM GOO_SIM_STEP_LIMIT GOO_SIM_TIME_LIMIT_NS GOO_SIM_WORKERS GOO_SIM_FAULTS

# shellcheck source=scripts/strip_asan_notice.sh
. "$ROOT/scripts/strip_asan_notice.sh" || exit 2

CONTRACT_SEEDS=40
CONTRACT_ROWS_MIN=27   # fewer lines than this and the reference shows too little
REFUSED_ACTS="send_invalid recv_invalid send_closed close_closed after_peer_closed"

# World and number of seeds, in pairs.
WORLDS="1:20 2:300 4:60"
REPLAY_SEEDS=5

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

# $1 world, $2 seeds, $3 binary: 0 when every seed gives the serial result. The
# FAIL line has the count, the verdict of the first bad seed, and what its
# sockets lost.
check_world() {
	local world="$1" n="$2" bin="$3" seed code header label lost bad=0 first=""
	for ((seed = 1; seed <= n; seed++)); do
		# Empty before the run, so that an old trace is never read, and empty after
		# a good run: a trace has up to 2 MB, and $W is in memory.
		: >"$W/tr/$seed.trace"
		GOO_SIM_SEED="$seed" GOO_SIM_TRACE_DIR="$W/tr" capture "$W/sim" "$bin" "$world"
		code="$(cat "$W/sim.rc")"
		if [ "$code" -eq 0 ] && grep -q "^ranks correct: $world " "$W/sim.out"; then
			: >"$W/tr/$seed.trace"
			continue
		fi
		bad=$((bad + 1))
		[ -z "$first" ] || continue
		header=""; label="no-trace"; lost=0
		if [ -s "$W/tr/$seed.trace" ]; then
			IFS= read -r header <"$W/tr/$seed.trace"
			[[ $header =~ \ verdict=([a-z0-9-]+)\  ]] && label="${BASH_REMATCH[1]}"
			lost="$(awk '$4 == "far_close" && $6 ~ /^b=/ { sub("b=", "", $6); n += $6 } END { print n + 0 }' "$W/tr/$seed.trace")"
		fi
		first="seed $seed: exit $code, verdict=$label, $lost message(s) lost at a close: $(head -2 "$W/sim.out" "$W/sim.err" | tr '\n' '|')"
	done
	[ "$bad" -eq 0 ] || { red "world $world: $bad of $n seeds, first $first"; return 1; }
	echo "    ok: world $world: $n seeds give the serial result"
}

# $1 world, $2 seeds, $3 binary: 0 when each seed writes one trace, two times.
check_replay() {
	local world="$1" n="$2" bin="$3" seed
	for ((seed = 1; seed <= n; seed++)); do
		: >"$W/tr/$seed.trace"
		: >"$W/tr2/$seed.trace"
		GOO_SIM_SEED="$seed" GOO_SIM_TRACE_DIR="$W/tr" capture "$W/sim" "$bin" "$world"
		GOO_SIM_SEED="$seed" GOO_SIM_TRACE_DIR="$W/tr2" capture "$W/sim" "$bin" "$world"
		[ -s "$W/tr/$seed.trace" ] && cmp -s "$W/tr/$seed.trace" "$W/tr2/$seed.trace" && continue
		red "world $world, seed $seed: two runs wrote different traces, or none"
		return 1
	done
	echo "    ok: world $world: $n seeds replay byte for byte"
}

# $1 label, $2 file, then regular expressions: 0 when each one matches a line, in
# this sequence.
lines_match() {
	local label="$1" file="$2" from=1 re at; shift 2
	for re in "$@"; do
		at="$(tail -n "+$from" "$file" | grep -nE -m1 -- "$re" | cut -d: -f1)"
		if [ -z "$at" ]; then
			red "$label: no line from line $from on matches /$re/: $(head -c 700 "$file" | tr '\n' '|')"
			return 1
		fi
		from=$((from + at))
	done
	echo "    ok: $label"
}

if [ "${1:-}" = "--self-test" ]; then
	SELF="$PROBE --self-test"
	W="$(mktemp -d)" || die "mktemp -d failed"
	trap 'rm -rf "$W"' EXIT
	mkdir "$W/tr" "$W/tr2"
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
	# shellcheck disable=SC2016 # the stubs expand it
	{
		trace='printf "# goo-sim trace v1 seed=%s verdict=%s detail=x\n1 2 3 far_close a=4 b=5\n%s\n" "$GOO_SIM_SEED"'
		put='>"$GOO_SIM_TRACE_DIR/$GOO_SIM_SEED.trace"'
		stub "$W/w_good" "$trace pass x $put; echo \"ranks correct: 2 rounds: 9\""
		stub "$W/w_hang" "$trace deadlock x $put; [ \$GOO_SIM_SEED = 3 ] && exit 10; echo \"ranks correct: 2 rounds: 9\""
		stub "$W/w_wrong" "$trace pass x $put; echo \"ranks correct: 1 rounds: 9\""
		stub "$W/w_random" "$trace pass \$\$ $put; echo \"ranks correct: 2 rounds: 9\""
		stub "$W/w_none" 'echo "ranks correct: 2 rounds: 9"'
	}
	check_world 2 3 "$W/w_good" >/dev/null; expect "a world with the serial result is green" 0 $?
	check_world 2 3 "$W/w_wrong" >/dev/null; expect "a wrong rank is red" 1 $?
	check_world 2 3 "$W/w_hang" >"$W/said"; expect "a hang in one seed is red" 1 $?
	grep -q 'world 2: 1 of 3 seeds, first seed 3: exit 10, verdict=deadlock, 5 message(s) lost' "$W/said"; expect "the FAIL line has the verdict and the loss" 0 $?
	check_replay 2 2 "$W/w_good" >/dev/null; expect "equal traces are green" 0 $?
	check_replay 2 2 "$W/w_random" >/dev/null; expect "traces that differ are red" 1 $?
	check_replay 2 2 "$W/w_none" >/dev/null; expect "no trace is red" 1 $?
	printf 'one\ntwo\nthree\n' >"$W/lines"
	lines_match seq "$W/lines" '^one$' '^three$' >/dev/null; expect "lines in sequence are green" 0 $?
	lines_match seq "$W/lines" '^three$' '^one$' >/dev/null; expect "lines in another sequence are red" 1 $?
	lines_match seq "$W/lines" '^four$' >/dev/null; expect "a missing line is red" 1 $?
	if [ "$fails" -ne 0 ]; then echo "$SELF: $fails check(s) failed"; exit 1; fi
	echo "$SELF: PASS"
	exit 0
fi
[ "$#" -eq 1 ] || die "usage: $0 contract | world | report | --self-test"

[ -x "$COMPILER" ] || die "compiler not found at $COMPILER"
# An ipc path has at most 107 bytes, so the directory is a short one in /tmp.
W="$(mktemp -d /tmp/goo.XXXXXX)" || die "mktemp -d failed"
trap 'rm -rf "$W"' EXIT
mkdir "$W/tr" "$W/tr2"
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
world)
	build "$W/model" "$SIMCLI/far_world.goo" --sim -O 2
	for pair in $WORLDS; do
		check_world "${pair%:*}" "${pair#*:}" "$W/model" || rc=1
	done
	check_replay 2 "$REPLAY_SEEDS" "$W/model" || rc=1
	;;
report)
	lost='step [0-9]+: socket 1 closed and lost 3 messages for socket 0$'
	waits='at the end: socket 0 waits for a message from socket 1, which closed at step [0-9]+$'
	"$COMPILER" run --sim --seed=4 --trace-dir="$W/tr" "$SIMCLI/far_lost.goo" >"$W/o" 2>&1 </dev/null
	lines_match "goo run --sim names the lost messages" "$W/o" '^128 values$' "^goo: sim: $lost" "^goo: sim: $waits" \
		'^goo: sim: seed 4 ended deadlock; replay: ' || rc=1
	cd "$SIMCLI" || die "cannot enter $SIMCLI"
	"$COMPILER" test --sim --seeds=2 --trace-dir="$W/tr" pkg_far_lost >"$W/o" 2>&1 </dev/null
	lines_match "goo test --sim names them for each seed" "$W/o" '^sim: seed 1 deadlock$' "^      $lost" "^      $waits" \
		'^      replay: ' '^sim: seed 2 deadlock$' "^      $lost" '^sim: 2 seeds: 2 deadlock$' || rc=1
	"$COMPILER" run --sim --seed=4 --trace-dir="$W/tr" shapes/dead_far_send_full.goo >"$W/o" 2>&1 </dev/null
	lines_match "a send that waits is not a receive" "$W/o" \
		'^goo: sim: at the end: socket 0 waits to send, and it never had a peer$' || rc=1
	"$COMPILER" run --sim --seed=4 --trace-dir="$W/tr" shapes/dead_far_main.goo >"$W/o" 2>&1 </dev/null
	lines_match "a receive with no peer" "$W/o" \
		'^goo: sim: at the end: socket 0 waits for a message, and it never had a peer$' || rc=1
	closed_wait='^goo: sim: at the end: socket 1 waits for a message from socket 0, which closed at step [0-9]+$'
	"$COMPILER" run --sim --seed=2 --trace-dir="$W/tr" far_lost_on_way.goo >"$W/o" 2>&1 </dev/null
	lines_match "a message that left after the close" "$W/o" \
		'^goo: sim: step [0-9]+: socket 1 lost message 1, because socket 0 closed$' "$closed_wait" || rc=1
	"$COMPILER" run --sim --seed=1 --trace-dir="$W/tr" far_lost_next_peer.goo >"$W/o" 2>&1 </dev/null
	lines_match "a loss names the peer that closed" "$W/o" \
		'^goo: sim: step [0-9]+: socket 0 lost message 1, because socket 1 closed$' \
		'^goo: sim: at the end: socket 2 waits for a message from socket 0$' || rc=1
	"$COMPILER" run --sim --seed=1 --trace-dir="$W/tr" far_unread.goo >"$W/o" 2>&1 </dev/null
	lines_match "a message that nobody read" "$W/o" \
		'^goo: sim: step [0-9]+: socket 0 closed and did not read 1 message of socket 1$' "$closed_wait" || rc=1
	GOO_SIM_STEP_LIMIT=100000000 GOO_SIM_TIME_LIMIT_NS=10000000000000 \
		"$COMPILER" run --sim --seed=1 --trace-dir="$W/tr" far_old_peer.goo >"$W/o" 2>&1 </dev/null
	lines_match "a peer from long ago" "$W/o" '^goo: sim: at the end: socket 0 waits for a message from socket 1$' || rc=1
	: >"$W/tr/1.trace"
	build "$W/next" far_close_next_peer.goo --sim
	for ((seed = 1; seed <= CONTRACT_SEEDS; seed++)); do
		GOO_SIM_SEED="$seed" GOO_SIM_TRACE_DIR="$W/tr" capture "$W/sim" "$W/next"
		: >"$W/tr/$seed.trace"
		[ "$(cat "$W/sim.rc" "$W/sim.out" "$W/sim.err" | tr '\n' ' ')" = "0 closed " ] && continue
		red "CloseAfterPeer with a next peer, seed $seed: $(cat "$W/sim.rc" "$W/sim.out" "$W/sim.err" | tr '\n' '|')"
		rc=1
		break
	done
	# The programs that end with no socket in a wait: program, verdict.
	for row in shapes/dead_select_main:deadlock far_idle:time-limit; do
		"$COMPILER" run --sim --seed=4 --trace-dir="$W/tr" "${row%:*}.goo" >"$W/o" 2>&1 </dev/null
		lines_match "${row%:*} names no socket" "$W/o" "^goo: sim: seed 4 ended ${row#*:}; replay: " || rc=1
		if grep -q socket "$W/o"; then red "${row%:*} names a socket: $(tr '\n' '|' <"$W/o")"; rc=1; fi
	done
	;;
*) die "unknown mode '$1'" ;;
esac

if [ "$rc" -eq 0 ]; then echo "$PROBE $1: PASS"; else echo "$PROBE $1: FAIL"; fi
exit "$rc"
