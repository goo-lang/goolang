#!/usr/bin/env bash
# sim_disk_probe.sh: the files of a program under --sim, on the simulated disk
# (src/runtime/sim/sim_disk.c).
#
# Usage: scripts/sim_disk_probe.sh
#        scripts/sim_disk_probe.sh --self-test
#
# tests/sim_cli/disk_contract.goo shows each rule of the files that a program can see. It
# runs one time on the real disk, and that output is the reference. Then:
#
#   - under --sim, seeds 1..CONTRACT_SEEDS give the same stdout, stderr and exit code;
#   - they run in the directory with the files of the reference run. The simulated disk is
#     empty, so the program does not see them, and no run changes them;
#   - the seeds use each way to read: from memory, and from the disk;
#   - a seed gives the same trace two times.
#
# tests/sim_cli/disk_limits.goo reaches each limit of the simulated disk.
#
# --self-test drives the comparisons of this file with stubs. It needs no compiler.
#
# Exit: 0 pass, 1 the gate is red (a FAIL line says why), 2 the probe's own tool failure.
set -u
ulimit -c 0 2>/dev/null

PROBE="sim-disk-probe"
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

CONTRACT_SEEDS=40
CONTRACT_ROWS_MIN=100   # fewer lines than this and the reference shows too little
REPLAY_SEEDS=5

# shellcheck source=scripts/sim_probe_lib.sh
. "$ROOT/scripts/sim_probe_lib.sh" || exit 2

# $1 directory: the name, the size and the bytes of each file in it.
files_of() {
	(cd "$1" && find . -type f -exec cksum {} + | LC_ALL=C sort -k3)
}

# $1 file with the state before, $2 directory: 0 when it has the same files now.
same_files() {
	files_of "$2" >"$W/files.now"
	[ -s "$1" ] || { red "there is no file to compare"; return 1; }
	cmp -s "$1" "$W/files.now" && { echo "    ok: the files of the computer did not change"; return 0; }
	red "a simulated run changed the files of the computer: $(diff "$1" "$W/files.now" | head -4 | tr '\n' '|')"
	return 1
}

# $1 directory of traces, then patterns of records: 0 when each one occurs.
each_occurs() {
	local dir="$1" name; shift
	for name in "$@"; do
		grep -qrE " $name( |\$)" "$dir" || { red "no seed has a record $name"; return 1; }
	done
	echo "    ok: the seeds have the records $*"
}

W="$(mktemp -d)" || die "mktemp -d failed"
trap 'rm -rf "$W"' EXIT
mkdir "$W/tr" "$W/tr2" "$W/real"

if [ "${1:-}" = "--self-test" ]; then
	SELF="$PROBE --self-test"
	files_of "$W/real" >"$W/before"
	same_files "$W/before" "$W/real" >/dev/null; expect "a reference with no file is red" 1 $?
	echo text >"$W/real/a"; files_of "$W/real" >"$W/before"
	same_files "$W/before" "$W/real" >/dev/null; expect "equal files are green" 0 $?
	echo test >"$W/real/a"
	same_files "$W/before" "$W/real" >/dev/null; expect "other bytes are red" 1 $?
	echo text >"$W/real/a"; : >"$W/real/b"
	same_files "$W/before" "$W/real" >/dev/null; expect "a new file is red" 1 $?
	echo "1 2 3 disk_read a=4 b=5" >"$W/tr/1.trace"
	each_occurs "$W/tr" disk_read >/dev/null; expect "a record that occurs is green" 0 $?
	each_occurs "$W/tr" disk_read disk_cached >/dev/null; expect "a record that is absent is red" 1 $?
	each_occurs "$W/tr" 'disk_read a=[0-9]+ b=[1-9]' >/dev/null; expect "a record with its numbers is green" 0 $?
	each_occurs "$W/tr" 'disk_read a=[0-9]+ b=[6-9]' >/dev/null; expect "other numbers are red" 1 $?
	end_self_test
fi
[ "$#" -eq 0 ] || die "usage: $0 [--self-test]"
[ -x "$COMPILER" ] || die "compiler not found at $COMPILER"

build() { # output, source, then flags
	local out="$1" src="$ROOT/tests/sim_cli/$2"; shift 2
	"$COMPILER" build "$@" -o "$out" "$src" >"$W/build.log" 2>&1 </dev/null && [ -x "$out" ] ||
		{ sed 's/^/    /' "$W/build.log"; die "goo build $* of $src failed"; }
}
build "$W/disk" disk_contract.goo
build "$W/model" disk_contract.goo --sim
build "$W/limits" disk_limits.goo --sim

cd "$W/real" || die "cannot enter $W/real"
capture "$W/ref" "$W/disk"
[ "$(cat "$W/ref.rc")" -eq 0 ] || { cat "$W/ref.out" "$W/ref.err"; die "the reference run on the real disk failed"; }
rows="$(wc -l <"$W/ref.out")"
[ "$rows" -ge "$CONTRACT_ROWS_MIN" ] || die "the reference has $rows lines, want at least $CONTRACT_ROWS_MIN"

rc=0
files_of "$W/real" >"$W/before"
check_contract "rules" "$W/ref" "$W/model" || rc=1
same_files "$W/before" "$W/real" || rc=1
# A small read too can come from the disk, and not from memory only.
each_occurs "$W/tr" disk_cached 'disk_read a=[0-9]+ b=[1-9]' || rc=1
check_replay "disk" "$REPLAY_SEEDS" "$W/model" || rc=1
# The argument, the exit code (15 is the verdict of a limit), and what the run says.
while IFS='|' read -r limit code want; do
	GOO_SIM_SEED=1 GOO_SIM_TRACE_DIR="$W/tr" capture "$W/sim" "$W/limits" "$limit"
	said="$(cat "$W/sim.out"; sed -n '1s/.* verdict=/verdict=/p' "$W/tr/1.trace")"
	if [ "$(cat "$W/sim.rc")" -eq "$code" ] && [[ "$said" == *"$want"* ]]; then
		echo "    ok: the limit of the $limit"
	else
		red "the limit of the $limit: exit $(cat "$W/sim.rc"), want $code: $said"
		rc=1
	fi
done <<'ROWS'
bytes|15|detail=limit-disk-bytes
replaced files|0|no limit
files|15|detail=limit-disk-files
opens|0|1024 open one: too many open files
ROWS

if [ "$rc" -eq 0 ]; then echo "$PROBE: PASS"; else echo "$PROBE: FAIL"; fi
exit "$rc"
