#!/usr/bin/env bash
# sim_stop_probe.sh: `goo test --sim` with --fault=power-cut and --fault=kill. A stop ends a
# test, and the test starts again on the disk that is left (src/runtime/sim/disk_stop.c).
#
# Usage: scripts/sim_stop_probe.sh
#        scripts/sim_stop_probe.sh --self-test
#
# tests/sim_cli/pkg_store keeps a number in a file, in the correct way. This probe makes two
# other stores, each without one line. Then:
#
#   - the correct store passes under both faults, and the run had stops that lost a change;
#   - a power cut finds the missing Sync;
#   - a power cut finds a store without the Sync of the directory, which confirms a number
#     too early. Only crash.Confirmed can show that, because the disk has a correct number;
#   - a process stop loses nothing, so the store without Sync passes under `kill` alone;
#   - the replay line of a failed seed gives the same report;
#   - --power-cut-at=1 stops each test one time, before its first operation;
#   - tests/sim_cli/pkg_log appends records to a file. It passes under torn-block and
#     sync-error, and three logs with one other line fail, each under its own fault only;
#   - a stop at the end of the program occurs: the last write is not safe without a Sync.
#
# --self-test drives the comparisons of this file with texts. It needs no compiler.
#
# Exit: 0 pass, 1 the gate is red (a FAIL line says why), 2 the probe's own tool failure.
set -u
ulimit -c 0 2>/dev/null

PROBE="sim-stop-probe"
if [ -n "${TEST_SRCDIR:-}" ]; then
	ROOT="$TEST_SRCDIR/${TEST_WORKSPACE:-_main}"
else
	ROOT="$(cd "$(dirname "$0")/.." && pwd)"
fi
COMPILER="${COMPILER:-$ROOT/bin/goo}"
case "$COMPILER" in /*) ;; *) COMPILER="$PWD/$COMPILER" ;; esac
case "${GOO_RUNTIME_SIM:-/}" in /*) ;; *) export GOO_RUNTIME_SIM="$PWD/$GOO_RUNTIME_SIM" ;; esac
case "${GOO_RUNTIME:-/}" in /*) ;; *) export GOO_RUNTIME="$PWD/$GOO_RUNTIME" ;; esac
export GOOROOT="${GOOROOT:-$ROOT}"
unset GOO_SIM_PREEMPT_PPM GOO_SIM_STEP_LIMIT GOO_SIM_TIME_LIMIT_NS GOO_SIM_WORKERS GOO_SIM_FAULTS

SEEDS=100

# shellcheck source=scripts/sim_probe_lib.sh
. "$ROOT/scripts/sim_probe_lib.sh" || exit 2

# $1 label, $2 exit code, $3 a regular expression for one line, $4 the prefix of a run: 0
# when the run ended with the code and has the line.
ran() {
	if [ "$(cat "$4.rc")" -ne "$2" ]; then
		red "$1: exit $(cat "$4.rc"), want $2: $(tail -5 "$4.out" | tr '\n' '|') $(head -3 "$4.err" | tr '\n' '|')"
		return 1
	fi
	grep -qE -- "$3" "$4.out" || { red "$1: no line for '$3': $(tail -5 "$4.out" | tr '\n' '|')"; return 1; }
	echo "    ok: $1"
}

# $1 label, $2 text, $3 the prefix of a run: 0 when no line has the text.
lacks() {
	! grep -qF -- "$2" "$3.out" && return 0
	red "$1: '$2' is in the output: $(grep -F -m1 -- "$2" "$3.out")"
	return 1
}

# $1 the prefix of a run: the report of its first failed seed.
first_report() {
	awk '/^sim: seed /{n++} n==1 && /^(sim: seed|      )/' "$1.out"
}

W="$(mktemp -d)" || die "mktemp -d failed"
trap 'rm -rf "$W"' EXIT

if [ "${1:-}" = "--self-test" ]; then
	SELF="$PROBE --self-test"
	printf 'sim: 12 power cuts, 3 of them lost a change\n' >"$W/a.out"; : >"$W/a.err"; echo 0 >"$W/a.rc"
	ran cuts 0 '^sim: [1-9][0-9]* power cuts, [1-9]' "$W/a" >/dev/null; expect "cuts that lost a change are green" 0 $?
	ran cuts 1 '^sim: [1-9][0-9]* power cuts, [1-9]' "$W/a" >/dev/null; expect "another exit code is red" 1 $?
	printf 'sim: 12 power cuts, 0 of them lost a change\n' >"$W/a.out"
	ran cuts 0 '^sim: [1-9][0-9]* power cuts, [1-9]' "$W/a" >/dev/null; expect "cuts that lost nothing are red" 1 $?
	lacks text "lost a" "$W/a" >/dev/null; expect "a text that occurs is red" 1 $?
	lacks text "mismatch" "$W/a" >/dev/null; expect "a text that does not occur is green" 0 $?
	printf 'panic\nsim: seed 1 x\n      cut\nsim: seed 2 y\n      cut\n' >"$W/a.out"
	[ "$(first_report "$W/a")" = "$(printf 'sim: seed 1 x\n      cut')" ]; expect "the first report is one seed" 0 $?
	end_self_test
fi
[ "$#" -eq 0 ] || die "usage: $0 [--self-test]"
[ -x "$COMPILER" ] || die "compiler not found at $COMPILER"

mkdir "$W/good" "$W/log" "$W/tr" || die "mkdir failed"
cp "$ROOT"/tests/sim_cli/pkg_store/*.goo "$W/good/" || die "cannot copy the store"
cp "$ROOT"/tests/sim_cli/pkg_log/*.goo "$W/log/" || die "cannot copy the log"

# $1 the package to copy, $2 its source file, $3 the name of the copy, $4 the text of the
# line to change, $5 the new line, or nothing.
wrong_copy() {
	[ "$(grep -cF -- "$4" "$W/$1/$2")" -eq 1 ] || die "$1/$2 does not have one line '$4'"
	cp -r "$W/$1" "$W/$3" || die "cannot copy $1"
	OLD="$4" NEW="$5" awk 'index($0, ENVIRON["OLD"]) { if (ENVIRON["NEW"] != "") print ENVIRON["NEW"]; next } { print }' \
		"$W/$1/$2" >"$W/$3/$2" || die "cannot write $3"
}
wrong_copy good store.goo no_sync 'err = f.Sync() // before the name leads to the data' ''
wrong_copy good store.goo early 'dir.Sync() // before the caller can confirm n' ''
wrong_copy log log.goo log_small 'const recordBytes = 4096' 'const recordBytes = 512'
wrong_copy log log.goo log_no_check '!= checksum(l.Records, amount) { break }' ''
wrong_copy log log.goo log_again 'l.write(b) // a failed Sync lost the record' ''
cd "$W" || die "cannot enter $W"

store() { # prefix, package, then flags
	local to="$1" pkg="$2"; shift 2
	capture "$W/$to" "$COMPILER" test --sim --trace-dir="$W/tr" "$@" "./$pkg"
}

rc=0
CUTS='^sim: [1-9][0-9]* power cuts, [1-9][0-9]* of them lost a change, [1-9][0-9]* of them came after a crash\.Confirm$'
STOPS='^sim: [1-9][0-9]* process stops$'
store good good --seeds="$SEEDS" --fault=power-cut,kill
ran "the correct store passes after power cuts" 0 "$CUTS" "$W/good" || rc=1
ran "the correct store passes after process stops" 0 "$STOPS" "$W/good" || rc=1

store cut no_sync --seeds="$SEEDS" --fault=power-cut
ran "a power cut finds the missing Sync" 1 'power cut before disk operation [0-9]+ \(.*\), lost: 1 of 1 sectors of count$' "$W/cut" || rc=1
ran "a power cut comes also at the end of the program" 1 'power cut at the end of the program' "$W/cut" || rc=1
lacks "each failed seed replays" "mismatch" "$W/cut" || rc=1

# Without the Sync of the directory, the store confirms a number that a cut can take back.
store early early --seeds="$SEEDS" --fault=power-cut
ran "a power cut finds a promise that comes too early" 1 'the file has [0-9]+, and [0-9]+ is confirmed$' "$W/early" || rc=1
lacks "that store has no damaged file" "is damaged" "$W/early" || rc=1

store kill no_sync --seeds="$SEEDS" --fault=kill
ran "a process stop loses nothing" 0 "$STOPS" "$W/kill" || rc=1

seed="$(sed -n 's/^sim: seed \([0-9]*\) .*/\1/p' "$W/cut.out" | head -1)"
store again no_sync --seeds=1 --first-seed="${seed:-1}" --fault=power-cut
if [ -n "$seed" ] && [ "$(first_report "$W/cut")" = "$(first_report "$W/again")" ]; then
	echo "    ok: seed $seed gives the same report again"
else
	red "seed ${seed:-none} gives another report: $(first_report "$W/again" | tr '\n' '|')"
	rc=1
fi

store first good --seeds=10 --fault=power-cut --power-cut-at=1
ran "--power-cut-at=1 stops each test one time" 0 '^sim: 20 power cuts, 0 of them lost a change, 0 of them came after a crash\.Confirm$' "$W/first" || rc=1

# The package, the faults, the exit code, and what the run says.
while IFS='|' read -r pkg faults code want; do
	store disk "$pkg" --seeds="$SEEDS" --fault="$faults"
	ran "$pkg under $faults" "$code" "$want" "$W/disk" || rc=1
	lacks "$pkg under $faults" "mismatch" "$W/disk" || rc=1
done <<'ROWS'
good|power-cut,sync-error,torn-block|0|seeds: [0-9]+ pass$
log|power-cut,sync-error,torn-block|0|seeds: [0-9]+ pass$
log_small|power-cut|0|seeds: [0-9]+ pass$
log_small|power-cut,torn-block|1|lost: .*a damaged block of log
log_no_check|power-cut,torn-block|1|the log has [0-9]+ records with the total
log_again|power-cut|0|seeds: [0-9]+ pass$
log_again|power-cut,sync-error|1|after [0-9]+ failed Syncs?, lost: nothing$
log_again|sync-error|1|fault sync-error: Sync [0-9]+ of a file failed, and its bytes are lost$
ROWS

if [ "$rc" -eq 0 ]; then echo "$PROBE: PASS"; else echo "$PROBE: FAIL"; fi
exit "$rc"
