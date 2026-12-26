#!/usr/bin/env bash
# release-plan-scaling-probe: a function with many variables compiles in a short time (#694).
#
# The release plan asks which local may hold which value. That once took time that grew with
# the fourth power of the number of locals: 200 locals took 7 seconds, and 400 more than 100.
# Each program here has one function with 400 locals and 400 calls. Each call gets an address,
# &cells[0] or the address of a local, and not only the value cells[0]: the callee can write
# through an address, so the plan must ask who shares that array. The programs differ in what a
# local is, because the plan has more than one loop over the locals.
#
# The limit is CPU time and not wall time, so other work on the computer does not matter.
#
# Usage: scripts/release_plan_scaling_probe.sh [--self-test]
# Exit: 0 pass, 1 fail, 2 the check could not run.
set -u

SELF="release-plan-scaling-probe"
LOCALS=400
LIMIT="${SCALING_CPU_SECONDS:-10}"
die() { echo "$SELF: TOOL FAILURE: $*" >&2; exit 2; }
fail() { echo "$SELF: FAIL: $*"; exit 1; }

if [ -n "${TEST_SRCDIR:-}" ]; then
	ROOT="$TEST_SRCDIR/${TEST_WORKSPACE:-_main}"
else
	ROOT="$(cd "$(dirname "$0")/.." && pwd)"
fi
COMPILER="${COMPILER:-$ROOT/bin/goo}"
case "$COMPILER" in /*) ;; *) COMPILER="$PWD/$COMPILER" ;; esac
[ -x "$COMPILER" ] || die "no compiler at $COMPILER"
unset GOO_ARC_RELEASE
W="$(mktemp -d "${TEST_TMPDIR:-/tmp}/goo.XXXXXX")" || die "cannot make a directory"
trap 'rm -rf "$W"' EXIT

SHAPES="scalar owner view address field append rebind loop loop_address"

# The statements of local number N, for each shape.
body() {
	case "$1" in
		scalar | loop) echo 'vN := first(&cells[0]); fmt.Println(vN)' ;;
		owner) echo 'vN := []string{text + "x"}; fmt.Println(first(&cells[0]), vN[0])' ;;
		view) echo 'vN := cells[1:]; fmt.Println(first(&cells[0]), len(vN))' ;;
		address | loop_address) echo 'var vN int64 = N; fmt.Println(first(&vN))' ;;
		field) echo 'vN := box{row: []int64{N}}; vN.row[0] = first(&cells[0]); fmt.Println(vN.row[0])' ;;
		append) echo 'vN := []string{}; vN = append(vN, text + "y"); fmt.Println(first(&cells[0]), vN[0])' ;;
		rebind) echo 'vN := text + "a"; vN = vN + "b"; fmt.Println(first(&cells[0]), vN)' ;;
	esac
}

program() {
	local shape="$1" open="" close=""
	case "$shape" in loop*) open="for r := 0; r < 2; r++ {"; close="}" ;; esac
	cat <<HEAD
package main

import "fmt"

type box struct {
	row []int64
}

func first(p *int64) int64 { return *p }

func main() {
	cells := []int64{1, 2}
	text := "t"
	fmt.Println(cells[0], text, len(box{}.row))
	$open
HEAD
	body "$shape" | awk -v n="$LOCALS" '{ for (i = 0; i < n; i++) { s = $0; gsub(/vN/, "v" i, s); gsub(/N/, i, s); print "\t" s } }'
	printf '\t%s\n}\n' "$close"
}

check() {
	local shape rc
	for shape in $SHAPES; do
		program "$shape" >"$W/$shape.goo"
		[ "$(grep -c "v$((LOCALS - 1))\b" "$W/$shape.goo")" -ge 1 ] || die "$shape: the program does not have $LOCALS locals"
		(ulimit -c 0; ulimit -t "$LIMIT"; exec env GOO_ARC_DEBUG=1 "$COMPILER" build --emit-llvm -o "$W/$shape.ll" "$W/$shape.goo") >"$W/$shape.log" 2>&1
		rc=$?
		case $rc in
			0) ;;
			137 | 152) fail "$shape: the compiler did not end in $LIMIT s of CPU time with $LOCALS locals (status $rc)" ;;
			*) head -5 "$W/$shape.log"; fail "$shape: the compiler did not accept the program (status $rc)" ;;
		esac
		# A run with no release plan is fast and proves nothing.
		grep -q "main: v$((LOCALS - 1)) -> RELEASE_" "$W/$shape.log" || die "$shape: the compiler made no release plan"
		grep -q "define.*main" "$W/$shape.ll" || fail "$shape: no code"
	done
	echo "$SELF: PASS ($(wc -w <<<"$SHAPES") programs with $LOCALS locals, at most $LIMIT s of CPU time each)"
}

self_test() {
	local rc
	printf '#!/usr/bin/env bash\nwhile :; do :; done\n' >"$W/slow"
	printf '#!/usr/bin/env bash\necho refused; exit 1\n' >"$W/refuses"
	chmod +x "$W/slow" "$W/refuses"
	SCALING_CPU_SECONDS=1 COMPILER="$W/slow" "$0" >"$W/log" 2>&1
	rc=$?
	if [ $rc -ne 1 ] || ! grep -q "did not end in 1 s" "$W/log"; then
		cat "$W/log"
		fail "self-test: green or wrong with a slow compiler (status $rc)"
	fi
	COMPILER="$W/refuses" "$0" >"$W/log" 2>&1
	rc=$?
	if [ $rc -ne 1 ] || ! grep -q "did not accept the program" "$W/log"; then
		cat "$W/log"
		fail "self-test: green or wrong with a compiler that refuses (status $rc)"
	fi
	printf '#!/usr/bin/env bash\nkill -SEGV $$\n' >"$W/crashes"
	printf '#!/usr/bin/env bash\nexit 0\n' >"$W/no_plan"
	chmod +x "$W/crashes" "$W/no_plan"
	COMPILER="$W/crashes" "$0" >"$W/log" 2>&1
	rc=$?
	if [ $rc -ne 1 ] || ! grep -q "did not accept the program (status 139)" "$W/log"; then
		cat "$W/log"
		fail "self-test: green or wrong with a compiler that crashes (status $rc)"
	fi
	COMPILER="$W/no_plan" "$0" >"$W/log" 2>&1
	rc=$?
	if [ $rc -ne 2 ] || ! grep -q "made no release plan" "$W/log"; then
		cat "$W/log"
		fail "self-test: green or wrong with a compiler that makes no release plan (status $rc)"
	fi
	echo "$SELF: self-test: PASS"
}

case "${1:-}" in
	"") check ;;
	--self-test) self_test ;;
	*) die "usage: $0 [--self-test]" ;;
esac
