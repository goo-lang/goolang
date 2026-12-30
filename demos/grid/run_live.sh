#!/usr/bin/env bash
# run_live.sh: draw the picture with one coordinator and five workers, as
# processes on this computer that speak TCP, and stop one worker in the middle.
#
# Usage: demos/grid/run_live.sh           kill the Frankfurt worker
#        demos/grid/run_live.sh --pause   pause it, so that its result comes late
#        demos/grid/run_live.sh --check   check both, with no picture
#
# PORT sets the port. --check is the gate //tests/probes:grid_live_probe.
#
# Exit: 0 good, 1 a check failed or a tile is missing, 2 it cannot start.
set -uo pipefail

# Under Bazel the runfiles root is the tree.
if [ -n "${TEST_SRCDIR:-}" ]; then
	ROOT="$TEST_SRCDIR/${TEST_WORKSPACE:-_main}"
else
	ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
fi
GOO="${COMPILER:-$ROOT/bin/goo}"
case "$GOO" in /*) ;; *) GOO="$PWD/$GOO" ;; esac
case "${GOO_RUNTIME:-/}" in /*) ;; *) export GOO_RUNTIME="$PWD/$GOO_RUNTIME" ;; esac
export GOOROOT="${GOOROOT:-$ROOT}"
DEMO="$ROOT/demos/grid"
FRANKFURT=2

[ -x "$GOO" ] || { echo "run_live: no compiler at $GOO (run make lexer first)" >&2; exit 2; }
WORK="$(mktemp -d)" || exit 2

# Stops only the processes that this shell started. A paused process gets the
# signal when it continues.
clean() {
	local p
	for p in $(jobs -pr); do kill -TERM "$p" && kill -CONT "$p"; done
	wait
} 2>/dev/null
trap 'clean; rm -rf "$WORK"' EXIT
trap 'exit 1' INT TERM

fail() { echo "run_live: FAIL: $*"; exit 1; }

# $1 directory of the sources, $2 program, $3 output
build() { "$GOO" -O 2 -o "$3" "$1/$2.goo" >"$3.log" 2>&1 || { cat "$3.log"; exit 2; }; }

# $1 process, $2 file, $3 line. Waits for the line while the process runs.
wait_for() {
	until grep -q "$3" "$2" 2>/dev/null; do
		kill -0 "$1" 2>/dev/null || return 1
		sleep 0.02
	done
}

# Starts a coordinator and five workers, and sets COORD, WORKERS and port. When
# another program uses the port, it tries a different one, unless PORT is set.
# $1 name of the run, $2 coordinator, $3 time limit, $4 time for each tile, $5 plain or nothing
start() {
	local name="$1" program="$2" limit="$3" tile="$4" region
	for _ in $(seq 20); do
		port="${PORT:-$((20000 + RANDOM % 12000))}"
		# shellcheck disable=SC2086 # $5 is one word or none
		if [ -n "${5:-}" ]; then
			timeout 30 "$program" "$port" 5 "$limit" "$WORK/$name.txt" plain >"$WORK/$name.out" 2>"$WORK/$name.err" &
		else
			timeout 30 "$program" "$port" 5 "$limit" "$WORK/$name.txt" 2>"$WORK/$name.err" &
		fi
		COORD=$!
		wait_for "$COORD" "$WORK/$name.err" '^listening' && break
		[ -z "${PORT:-}" ] && grep -q 'the port is in use' "$WORK/$name.err" || break
	done
	grep -q '^listening' "$WORK/$name.err" || { cat "$WORK/$name.err" >&2; exit 2; }
	WORKERS=()
	for region in 0 1 2 3 4; do
		"$WORK/worker" "$port" "$region" "$tile" 2>>"$WORK/$name.err" &
		WORKERS+=($!)
	done
}

# $1 name of the run, $2 number of tiles: waits until so many tiles are drawn.
drawn() { wait_for "$COORD" "$WORK/$1.err" "^$2 of 256 tiles" || fail "$1: no line '$2 of 256 tiles'"; }

# $1 name of the run, $2 number of tiles before the kill, $3 the worker
kill_worker() {
	drawn "$1" "$2"
	{ kill -9 "${WORKERS[$3]}" && wait "${WORKERS[$3]}"; } 2>/dev/null
}

# Pauses Frankfurt after $2 tiles, until there are $3 tiles. $1 name of the run
pause_frankfurt() {
	drawn "$1" "$2"
	kill -STOP "${WORKERS[$FRANKFURT]}"
	drawn "$1" "$3"
	kill -CONT "${WORKERS[$FRANKFURT]}"
}

show() {
	local plain="" limit=5000 rc
	[ "$1" = kill ] || limit=500
	if ! [ -t 1 ] || [ "$(tput cols 2>/dev/null || echo 0)" -lt 64 ] || [ "$(tput lines 2>/dev/null || echo 0)" -lt 28 ]; then
		plain=plain
		echo "This output is not a terminal of 64 columns and 28 lines, so there is no picture."
	fi
	start live "$WORK/coord" "$limit" 40 "$plain"
	if [ "$1" = pause ]; then
		pause_frankfurt live 64 192
	else
		kill_worker live 128 "$FRANKFURT"
	fi
	wait "$COORD"
	rc=$?
	[ -z "$plain" ] || cat "$WORK/live.out"
	if [ "$1" = pause ]; then
		echo "The Frankfurt worker paused for some time, so its result came late."
	else
		echo "The Frankfurt worker got kill -9 after 128 tiles."
	fi
	return "$rc"
}

build "$DEMO" coord "$WORK/coord" &
build "$DEMO" worker "$WORK/worker" &
wait %1 || exit 2
wait %2 || exit 2

case "${1:-}" in
"") show kill; exit ;;
--pause) show pause; exit ;;
--check) ;;
*) echo "usage: demos/grid/run_live.sh [--pause | --check]" >&2; exit 2 ;;
esac

# $1 name of the run, $2 the exit code that it must give
ends_with() {
	wait "$COORD"
	local rc=$?
	[ "$rc" -eq "$2" ] || fail "$1: exit $rc, wanted $2: $(cat "$WORK/$1.out" "$WORK/$1.err")"
}
complete() { cmp "$WORK/reference.txt" "$WORK/$1.txt" || fail "$1: the picture is wrong"; }
tiles_of() { sed -n "s/.*$2 \([0-9]*\).*/\1/p" "$WORK/$1.out"; }

grep -q 'left-- // THE BUG:' "$DEMO/grid/coordinator.goo" || {
	echo "run_live: FAIL: coordinator.goo has no line with THE BUG. Undo the repair with:"
	echo "    git checkout demos/grid/grid/coordinator.goo"
	exit 1
}
echo "unit: the tests of package tcp pass"
"$GOO" test "$DEMO/tcp" >"$WORK/unit.out" 2>&1 || fail "unit: $(cat "$WORK/unit.out")"

"$WORK/coord" 0 0 0 "$WORK/reference.txt" plain >/dev/null || fail "one process cannot draw the picture"

echo "kill: Frankfurt gets kill -9, and the picture is complete"
start kill "$WORK/coord" 5000 20 plain
kill_worker kill 64 "$FRANKFURT"
ends_with kill 0
complete kill
few="$(tiles_of kill Frankfurt)"
[ "$few" -ge 1 ] || fail "kill: Frankfurt drew no tile before the kill"
for region in Sydney Singapore "New York" "San Francisco"; do
	[ "$few" -lt "$(tiles_of kill "$region")" ] || fail "kill: $region drew no more than Frankfurt: $(cat "$WORK/kill.out")"
done

echo "all_dead: each worker gets kill -9, and the coordinator says so"
start all_dead "$WORK/coord" 5000 20 plain
for worker in 0 1 2 3 4; do kill_worker all_dead 64 "$worker"; done
began=$SECONDS
ends_with all_dead 1
[ $((SECONDS - began)) -le 5 ] || fail "all_dead: the coordinator needed more than 5 s"
grep -q '^no worker is left$' "$WORK/all_dead.out" || fail "all_dead: no line says that no worker is left"

echo "pause_bug: Frankfurt sleeps, its result comes late, and a tile is lost"
start pause_bug "$WORK/coord" 200 20 plain
pause_frankfurt pause_bug 64 128
ends_with pause_bug 1
grep -q '^missing tiles: ' "$WORK/pause_bug.out" || fail "pause_bug: no line names the missing tiles"

echo "pause: the same with the repair of one line, and the picture is complete"
mkdir "$WORK/repaired"
cp -r "$DEMO/coord.goo" "$DEMO/grid" "$DEMO/tcp" "$WORK/repaired"
sed -i 's|left-- // THE BUG:.*|if state[tile] != done { left-- }|' "$WORK/repaired/grid/coordinator.goo"
! cmp -s "$DEMO/grid/coordinator.goo" "$WORK/repaired/grid/coordinator.goo" || fail "pause: no line has the bug"
build "$WORK/repaired" coord "$WORK/coord_repaired"
start pause "$WORK/coord_repaired" 200 20 plain
pause_frankfurt pause 64 128
ends_with pause 0
complete pause

echo "picture: a terminal gets whole frames and the names in colour"
start picture "$WORK/coord" 5000 5 >"$WORK/picture.out"
ends_with picture 0
complete picture
blocks="$(grep -o '▀' "$WORK/picture.out" | wc -l)"
[ "$blocks" -ge 3072 ] && [ $((blocks % 1536)) -eq 0 ] ||
	fail "picture: $blocks characters, wanted two or more frames of 1536"
grep -q $'\x1b\[38;2;150;90;240mFrankfurt [0-9]' "$WORK/picture.out" || fail "picture: no Frankfurt in its colour"

echo "port_in_use: a second coordinator names the port"
start first "$WORK/coord" 5000 20 plain
timeout 30 "$WORK/coord" "$port" 5 5000 "$WORK/second.txt" plain >"$WORK/second.out" 2>&1
rc=$?
[ "$rc" -eq 2 ] && grep -q "127.0.0.1:$port: the port is in use" "$WORK/second.out" ||
	fail "port_in_use: exit $rc: $(cat "$WORK/second.out")"
ends_with first 0

echo "plain: a pipe gets no colours"
bash "$0" | cat >"$WORK/pipe.out"
grep -q '^the picture is complete$' "$WORK/pipe.out" || fail "plain: $(cat "$WORK/pipe.out")"
! grep -q $'\x1b' "$WORK/pipe.out" || fail "plain: the output has a colour code"
echo "run_live: each check is good"
