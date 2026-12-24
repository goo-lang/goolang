#!/usr/bin/env bash
# sim_fault_probe.sh - the network faults of --fault
# (docs/superpowers/specs/2026-12-24-simulated-network-design.md).
#
# Usage: scripts/sim_fault_probe.sh effects
#        scripts/sim_fault_probe.sh recover
#        scripts/sim_fault_probe.sh report
#        scripts/sim_fault_probe.sh --self-test
#
# effects   far_numbers.goo sends 400 numbers and counts what is wrong with them.
#           Over all seeds each fault changes its own counts and no other count,
#           a run with no fault has zeros, and the trace has the events of that
#           fault and of no other. Each lost number has one record. A break
#           loses what is on its way in the two directions. CloseAfterPeer sees
#           a break while the peer does nothing. `split` needs two ranks: when one goroutine
#           opens both sockets, nothing is lost.
# recover   far_resend.goo confirms and repeats each number, so it gives the
#           correct sum under each fault, and under all five together.
# report    a failed seed names the faults, and its replay line has the option.
#
# --self-test drives the check of the counts against made-up output.
#
# Exit: 0 every part holds; 1 a part does not; 2 the check could not run.
#
# Environment: COMPILER (default bin/goo), GOO_RUNTIME_SIM (the simulator
# archive), as in the other sim probes.
set -uo pipefail
ulimit -c 0 2>/dev/null

SELF="sim-fault-probe"
if [ -n "${TEST_SRCDIR:-}" ]; then
	ROOT="$TEST_SRCDIR/${TEST_WORKSPACE:-_main}"
else
	ROOT="$(cd "$(dirname "$0")/.." && pwd)"
fi
SEEDS=40
FAULTS="disconnect late loss repeat split"

# What each fault does to the counts of far_numbers.goo over all seeds: 0 is
# never, + is at least one time, * is not checked.
#   fault  lost  repeated  disordered  late  after
EXPECTED="
none        0  0  0  0  0
disconnect  +  0  0  0  +
late        0  0  0  +  0
loss        +  0  0  0  +
repeat      0  +  0  0  0
split       +  0  0  +  +
"

die() { echo "$SELF: TOOL FAILURE: $*" >&2; exit 2; }
red() { echo "$SELF: FAIL: $*"; }

W="$(mktemp -d "${TMPDIR:-/tmp}/goo.XXXXXX")" || die "cannot make a directory"
trap 'rm -rf "$W"' EXIT
mkdir "$W/tr" || die "cannot make the trace directory"

# $1 label, $2 the five sums, $3 the five expected signs: 0 when they agree.
sums_agree() {
	local label="$1" i ok=1
	local -a sum sign
	read -r -a sum <<<"$2"
	read -r -a sign <<<"$3"
	[ "${#sum[@]}" -eq 5 ] && [ "${#sign[@]}" -eq 5 ] || { red "$label: not five counts: '$2' for '$3'"; return 1; }
	for i in 0 1 2 3 4; do
		case "${sign[$i]}" in
		0) [ "${sum[$i]}" -eq 0 ] || ok=0 ;;
		+) [ "${sum[$i]}" -gt 0 ] || ok=0 ;;
		'*') ;;
		*) die "unknown sign '${sign[$i]}'" ;;
		esac
	done
	if [ "$ok" -eq 0 ]; then red "$label: lost, repeated, disordered, late, after = $2, want $3"; return 1; fi
	echo "    ok: $label: lost, repeated, disordered, late, after = $2"
}

if [ "${1:-}" = "--self-test" ]; then
	fails=0
	expect() { if [ "$2" = "$3" ]; then echo "    ok: $1"; else echo "$SELF --self-test: FAIL: $1: status $3, want $2"; fails=$((fails + 1)); fi; }
	(sums_agree a "3 0 0 0 9" "+ 0 0 0 +") >/dev/null; expect "equal signs are green" 0 $?
	(sums_agree a "0 0 0 0 9" "+ 0 0 0 +") >/dev/null; expect "a fault with no effect is red" 1 $?
	(sums_agree a "3 1 0 0 9" "+ 0 0 0 +") >/dev/null; expect "an effect of another fault is red" 1 $?
	(sums_agree a "3 7 0 0 9" "+ * 0 0 +") >/dev/null; expect "a count that is not checked is green" 0 $?
	(sums_agree a "" "+ 0 0 0 +") >/dev/null; expect "no counts are red" 1 $?
	if [ "$fails" -ne 0 ]; then echo "$SELF --self-test: FAIL"; exit 1; fi
	echo "$SELF --self-test: PASS"
	exit 0
fi

COMPILER="${COMPILER:-$ROOT/bin/goo}"
SIMCLI="$ROOT/tests/sim_cli"
export GOOROOT="${GOOROOT:-$ROOT}"
# shellcheck source=scripts/strip_asan_notice.sh
. "$ROOT/scripts/strip_asan_notice.sh" || exit 2
# Not realpath: under a sanitizer config the compiler is a wrapper that finds its
# clang beside the link in the runfiles.
case "$COMPILER" in /*) ;; *) COMPILER="$PWD/$COMPILER" ;; esac
case "${GOO_RUNTIME_SIM:-/}" in /*) ;; *) export GOO_RUNTIME_SIM="$PWD/$GOO_RUNTIME_SIM" ;; esac
[ -x "$COMPILER" ] || die "no compiler at $COMPILER"
unset GOO_SIM_STEP_LIMIT GOO_SIM_TIME_LIMIT_NS GOO_SIM_PREEMPT_PPM GOO_SIM_WORKERS GOO_SIM_FAULTS

build() {
	"$COMPILER" build --sim -O 2 -o "$1" "$2" >"$W/build.log" 2>&1 || die "cannot build $2: $(head -c 600 "$W/build.log")"
	[ -x "$1" ] || die "no program from $2"
}

# $1 fault list or none, $2 seed, then the program: its output is in $W/out, its
# status in RC, and its trace in $W/tr/<seed>.trace.
RC=0
run_seed() {
	local faults="$1" seed="$2"; shift 2
	: >"$W/tr/$seed.trace"
	if [ "$faults" = none ]; then
		GOO_SIM_SEED="$seed" GOO_SIM_TRACE_DIR="$W/tr" "$@" >"$W/out" 2>&1 </dev/null
	else
		GOO_SIM_FAULTS="$faults" GOO_SIM_SEED="$seed" GOO_SIM_TRACE_DIR="$W/tr" "$@" >"$W/out" 2>&1 </dev/null
	fi
	RC=$?
	strip_asan_notice "$W/out"
}

# $1 label, $2 fault or none, $3 expected signs, $4 is an event necessary, then
# the program.
check_effects() {
	local label="$1" fault="$2" signs="$3" need="$4" seed sums events=0 n other name; shift 4
	case "$fault" in   # the names of the records, as in sim_faults.h
	disconnect) name=fault_disc ;;
	repeat) name=fault_rep ;;
	*) name="fault_$fault" ;;
	esac
	: >"$W/counts"
	for ((seed = 1; seed <= SEEDS; seed++)); do
		run_seed "$fault" "$seed" "$@"
		[ "$RC" -eq 0 ] || { red "$label, seed $seed: exit $RC: $(head -c 400 "$W/out" | tr '\n' '|')"; return 1; }
		grep '^lost ' "$W/out" >>"$W/counts" || { red "$label, seed $seed: no counts"; return 1; }
		if [ "$fault" = none ]; then
			head -1 "$W/tr/$seed.trace" | grep -q ' faults=' && { red "$label, seed $seed: the header has faults="; return 1; }
		else
			head -1 "$W/tr/$seed.trace" | grep -q " faults=$fault " || { red "$label, seed $seed: no faults=$fault in the header"; return 1; }
		fi
		n="$(grep -c " $name " "$W/tr/$seed.trace")"
		other="$(grep ' fault_' "$W/tr/$seed.trace" | grep -vc " $name ")"
		[ "$other" -eq 0 ] || { red "$label, seed $seed: $other events of another fault"; return 1; }
		events=$((events + n))
		# Each lost number has one record that explains it.
		n="$(grep -cE ' (far_lost|fault_loss) ' "$W/tr/$seed.trace")"
		[ "$n" -eq "$(awk '/^lost / { print $2 }' "$W/out")" ] || { red "$label, seed $seed: $n records of a loss: $(tail -1 "$W/out")"; return 1; }
		: >"$W/tr/$seed.trace"
	done
	sums="$(awk '{ for (i = 0; i < 5; i++) s[i] += $(2 * i + 2) } END { print s[0], s[1], s[2], s[3], s[4] }' "$W/counts")"
	sums_agree "$label ($events faults)" "$sums" "$signs" || return 1
	if [ "$need" = yes ] && [ "$events" -eq 0 ]; then red "$label: no $name event"; return 1; fi
	if [ "$need" = no ] && [ "$events" -ne 0 ]; then red "$label: $events fault events"; return 1; fi
}

# Two ranks send to each other: 0 when a break lost messages of both sockets.
check_break_both() {
	local seed both=0
	for ((seed = 1; seed <= SEEDS; seed++)); do
		run_seed disconnect "$seed" "$W/numbers" both
		[ "$RC" -eq 0 ] || { red "break, seed $seed: exit $RC: $(head -c 400 "$W/out" | tr '\n' '|')"; return 1; }
		both=$((both + $(awk '$4 == "far_break" { step = $1; split("", lost) }
			$4 == "far_lost" && $1 == step && !($5 in lost) { lost[$5]; if (length(lost) == 2) n++ }
			END { print n + 0 }' "$W/tr/$seed.trace")))
		: >"$W/tr/$seed.trace"
	done
	[ "$both" -gt 0 ] || { red "break: no break lost messages of both sockets"; return 1; }
	echo "    ok: break: $both breaks lost messages of both sockets"
}

# Two dialers after each other: 0 when each message of the first one, socket 1, came
# or has a record of its loss, and the second one, socket 65, which sends nothing,
# loses none.
check_break_senders() {
	local seed breaks=0 account
	for ((seed = 1; seed <= SEEDS; seed++)); do
		run_seed late,split "$seed" "$W/senders"
		[ "$RC" -eq 0 ] || { red "two senders, seed $seed: exit $RC: $(head -c 400 "$W/out" | tr '\n' '|')"; return 1; }
		account="$(awk 'NR == FNR { got = $2; next }
			$4 == "far_close" && $5 == "a=1" { closed = substr($6, 3) }
			$4 == "far_lost" && $5 == "a=1" { lost++ }
			$4 == "far_lost" && $5 == "a=65" { wrong++ }
			END { print got + closed + lost, wrong + 0 }' "$W/out" "$W/tr/$seed.trace")"
		[ "$account" = "100 0" ] || { red "two senders, seed $seed: messages of the first and losses of the second: $account, want 100 0"; return 1; }
		breaks=$((breaks + $(grep -cE ' far_break (a=0 b=65|a=65 b=0)$' "$W/tr/$seed.trace")))
		: >"$W/tr/$seed.trace"
	done
	[ "$breaks" -gt 0 ] || { red "two senders: the connection of the second never broke"; return 1; }
	echo "    ok: two senders: $breaks breaks of the second, and each message of the first has its account"
}

# $1 fault: 0 when CloseAfterPeer ends at a break, and only then.
check_break_wait() {
	local fault="$1" seed breaks=0 want
	for ((seed = 1; seed <= SEEDS; seed++)); do
		run_seed "$fault" "$seed" "$W/wait"
		want=13
		if grep -q ' far_break ' "$W/tr/$seed.trace"; then want=0; breaks=$((breaks + 1)); fi
		[ "$RC" -eq "$want" ] || { red "CloseAfterPeer under $fault, seed $seed: exit $RC, want $want: $(head -c 400 "$W/out" | tr '\n' '|')"; return 1; }
		[ "$want" -ne 0 ] || [ "$(cat "$W/out")" = closed ] || { red "CloseAfterPeer under $fault, seed $seed: $(head -c 400 "$W/out" | tr '\n' '|')"; return 1; }
		: >"$W/tr/$seed.trace"
	done
	[ "$breaks" -ge 10 ] || { red "CloseAfterPeer under $fault: $breaks seeds of $SEEDS had a break, want 10"; return 1; }
	echo "    ok: CloseAfterPeer under $fault ended at the break in $breaks seeds"
}

# The reader is slow, so a message arrives and waits: 0 when a break keeps such a
# message. Number 1 is the first to arrive, and the first break after that, which
# must be before the reader starts at 2 s, must not lose it.
check_break_keeps() {
	local seed kept=0
	for ((seed = 1; seed <= SEEDS; seed++)); do
		run_seed disconnect "$seed" "$W/numbers" slow
		[ "$RC" -eq 0 ] || { red "slow reader, seed $seed: exit $RC: $(head -c 400 "$W/out" | tr '\n' '|')"; return 1; }
		kept=$((kept + $(awk '$4 == "far_break" { if (step || $2 > 1900000000) exit; step = $1 }
			step && $1 == step && $4 == "far_lost" { lost = 1; if ($6 == "b=1") one = 1 }
			END { print (lost && !one) + 0 }' "$W/tr/$seed.trace")))
		: >"$W/tr/$seed.trace"
	done
	[ "$kept" -gt 0 ] || { red "slow reader: each break lost a message that had arrived"; return 1; }
	echo "    ok: slow reader: a break kept the messages that had arrived in $kept seeds"
}

# RunFar with 4 ranks has 6 connections: a chain, and one from rank 0 to each
# other rank. 5 of them cross the split of ranks 0 and 2 against 1 and 3, and no
# split of one rank against three crosses 5: 0 when both kinds occur.
check_split_groups() {
	local seed
	: >"$W/groups"
	for ((seed = 1; seed <= SEEDS; seed++)); do
		run_seed split "$seed" "$W/world" 4
		case "$RC" in 0 | 1 | 2 | 10 | 13) ;; *) red "split groups, seed $seed: exit $RC"; return 1 ;; esac
		grep ' fault_split ' "$W/tr/$seed.trace" | grep -oE ' a=[0-9]+' >>"$W/groups"
		: >"$W/tr/$seed.trace"
	done
	if ! grep -q ' a=5$' "$W/groups" || ! grep -q ' a=[1-4]$' "$W/groups"; then
		red "split groups: want 5 connections, and fewer, got $(sort "$W/groups" | uniq -c | tr -s ' \n' ' ')"
		return 1
	fi
	echo "    ok: split groups:$(sort "$W/groups" | uniq -c | awk '{ printf " %s in %s", $2, $1 }')"
}

# Two pairs of ranks, so one pair can work while the other is split: 0 when no
# split starts before the last one ended.
check_split_once() {
	local seed many=0
	for ((seed = 1; seed <= SEEDS; seed++)); do
		run_seed split "$seed" "$W/numbers" pairs
		[ "$RC" -eq 0 ] || { red "two pairs, seed $seed: exit $RC: $(head -c 400 "$W/out" | tr '\n' '|')"; return 1; }
		awk '$4 == "fault_split" { if ($2 < end) exit 1; end = $2 + substr($6, 3) }' "$W/tr/$seed.trace" ||
			{ red "two pairs, seed $seed: a split starts in a split"; return 1; }
		[ "$(grep -c ' fault_split ' "$W/tr/$seed.trace")" -lt 2 ] || many=$((many + 1))
		: >"$W/tr/$seed.trace"
	done
	[ "$many" -gt 0 ] || { red "two pairs: no seed has two splits"; return 1; }
	echo "    ok: two pairs: no split in a split, $many seeds with more than one"
}

# Two dialers and one listener close after breaks: 0 when each seed ends.
check_break_close() {
	local seed other=0
	for ((seed = 1; seed <= SEEDS; seed++)); do
		run_seed disconnect "$seed" "$W/cut" close
		[ "$RC" -eq 0 ] || { red "close, seed $seed: exit $RC: $(head -c 400 "$W/out" | tr '\n' '|')"; return 1; }
		if grep -q ' far_connect a=0 b=2$' "$W/tr/$seed.trace"; then other=$((other + 1)); fi
		: >"$W/tr/$seed.trace"
	done
	[ "$other" -gt 0 ] || { red "close: the listener never took the other dialer"; return 1; }
	echo "    ok: close: the listener took the other dialer in $other seeds"
}

# $1 fault list: 0 when each seed gives the sum, and the seeds had a fault.
check_recover() {
	local faults="$1" seed events=0
	for ((seed = 1; seed <= SEEDS; seed++)); do
		run_seed "$faults" "$seed" "$W/resend"
		if [ "$RC" -ne 0 ] || [ "$(cat "$W/out")" != "sum 1830" ]; then
			red "recover from $faults, seed $seed: exit $RC: $(head -c 400 "$W/out" | tr '\n' '|')"
			return 1
		fi
		events=$((events + $(grep -c ' fault_' "$W/tr/$seed.trace")))
		: >"$W/tr/$seed.trace"
	done
	[ "$events" -gt 0 ] || { red "recover from $faults: no fault in $SEEDS seeds"; return 1; }
	echo "    ok: recover from $faults: $events faults in $SEEDS seeds"
}

# $1 label, $2 file, then regular expressions: 0 when each one matches a line, in
# this sequence.
lines_match() {
	local label="$1" file="$2" from=1 re at; shift 2
	for re in "$@"; do
		at="$(tail -n "+$from" "$file" | grep -nE -m1 -- "$re" | cut -d: -f1)"
		[ -n "$at" ] || { red "$label: no line from line $from on matches /$re/: $(head -c 700 "$file" | tr '\n' '|')"; return 1; }
		from=$((from + at))
	done
	echo "    ok: $label"
}

rc=0
case "${1:-}" in
effects)
	build "$W/numbers" "$SIMCLI/far_numbers.goo"
	rows=0
	while read -r fault signs; do
		[ -n "$fault" ] || continue
		need=yes; [ "$fault" = none ] && need=no
		check_effects "$fault" "$fault" "$signs" "$need" "$W/numbers" || rc=1
		rows=$((rows + 1))
	done <<<"$EXPECTED"
	[ "$rows" -eq 6 ] || die "$rows rows of 6"
	check_effects "repeat, slow reader" repeat "0 + 0 * 0" yes "$W/numbers" slow || rc=1
	check_effects "split with one rank" split "0 0 0 0 0" no "$W/numbers" one || rc=1
	build "$W/wait" "$SIMCLI/far_break_wait.goo"
	build "$W/world" "$SIMCLI/far_world.goo"
	check_break_both || rc=1
	check_break_keeps || rc=1
	check_break_wait disconnect || rc=1
	check_break_wait split || rc=1
	build "$W/senders" "$SIMCLI/far_two_senders.goo"
	check_break_senders || rc=1
	check_split_groups || rc=1
	check_split_once || rc=1
	build "$W/cut" "$SIMCLI/far_cut.goo"
	check_break_close || rc=1
	;;
recover)
	build "$W/resend" "$SIMCLI/far_resend.goo"
	for fault in $FAULTS "$(tr ' ' ',' <<<"$FAULTS")"; do check_recover "$fault" || rc=1; done
	;;
report)
	build "$W/numbers" "$SIMCLI/far_numbers.goo"
	cd "$SIMCLI" || die "cannot enter $SIMCLI"
	number='message [0-9]+ of socket 1$'
	for row in "loss:$number" "repeat:$number" "late:$number" 'disconnect:sockets [01] and [01]$' \
		'split:the ranks are in two groups for [0-9]+ ms, and 1 connection broke$'; do
		fault="${row%%:*}"
		for ((seed = 1; seed <= SEEDS; seed++)); do
			run_seed "$fault" "$seed" "$W/numbers" trust
			[ "$RC" -eq 0 ] || break
		done
		[ "$RC" -eq 2 ] || { red "report of $fault: exit $RC in seed $seed, want 2"; rc=1; continue; }
		"$COMPILER" run --sim --seed="$seed" --fault="$fault" --trace-dir="$W/tr" far_numbers.goo -- trust >"$W/out" 2>&1 </dev/null
		lines_match "goo run names $fault" "$W/out" "^goo: sim: step [0-9]+: fault $fault: ${row#*:}" \
			"^goo: sim: seed $seed ended program-exit; replay: goo run --sim --seed=$seed --sim-workers=8 --fault=$fault " || rc=1
	done
	build "$W/cut" "$SIMCLI/far_cut.goo"
	for ((seed = 1; seed <= SEEDS; seed++)); do
		run_seed disconnect "$seed" "$W/cut"
		grep -q ' far_cut a=1 b=0$' "$W/tr/$seed.trace" && break
	done
	"$COMPILER" run --sim --seed="$seed" --fault=disconnect --trace-dir="$W/tr" far_cut.goo >"$W/out" 2>&1 </dev/null
	lines_match "a connection that broke did not close" "$W/out" \
		'^goo: sim: step [0-9]+: socket 0 lost message [0-9]+, because its connection to socket [12] broke$' \
		'^goo: sim: at the end: socket 1 waits for a message from socket 0, whose connection broke at step [0-9]+$' || rc=1
	# The replay runs again with the same faults, or the driver says replay-mismatch.
	"$COMPILER" test --sim --seeds=2 --fault=late,loss --trace-dir="$W/tr" pkg_far_lost >"$W/out" 2>&1 </dev/null
	lines_match "goo test names the faults" "$W/out" '^sim: seed 1 deadlock$' '^      step [0-9]+: fault (loss|late): message' \
		'^      replay: goo test --sim --seeds=1 --first-seed=1 --sim-workers=8 --fault=late,loss pkg_far_lost$' || rc=1
	# A variable of the shell does not reach a run whose command line has no fault.
	GOO_SIM_FAULTS=loss "$COMPILER" run --sim --seed=3 --trace-dir="$W/tr" far_numbers.goo -- trust >"$W/out" 2>&1 </dev/null
	lines_match "no option, no fault" "$W/out" '^lost 0 repeated 0 disordered 0 late 0 after 0$' || rc=1
	;;
*) die "usage: $0 effects | recover | report | --self-test" ;;
esac

if [ "$rc" -ne 0 ]; then echo "$SELF $1: FAIL"; exit 1; fi
echo "$SELF $1: PASS"
