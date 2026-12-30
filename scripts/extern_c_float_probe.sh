#!/usr/bin/env bash
# extern-c-float-probe: float32 and float64 cross extern "C" by value.
#
#   run          build tests/extern_c_float/floats.goo at -O0 and -O2, link it with floats.c
#                and compare its output with expected.txt. The C compiler is CC_PROBE (GCC
#                without a sanitizer), so another compiler than LLVM selects the registers
#   sim          the same program under --sim: the right output for each seed, and the same
#                schedule two times for one seed
#   --self-test  the two modes go red when C has other types than the declaration
#
# Exit: 0 the mode holds; 1 it does not; 2 the check could not run.
set -u

SELF="extern-c-float-probe"
die() { echo "$SELF: TOOL FAILURE: $*" >&2; exit 2; }
fail() { echo "$SELF: FAIL: $*"; exit 1; }

if [ -n "${TEST_SRCDIR:-}" ]; then
	ROOT="$TEST_SRCDIR/${TEST_WORKSPACE:-_main}"
else
	ROOT="$(cd "$(dirname "$0")/.." && pwd)"
fi
COMPILER="${COMPILER:-$ROOT/bin/goo}"
DIR="${FLOAT_FIXTURES:-$ROOT/tests/extern_c_float}"
CC="${CC_PROBE:-gcc}"
# Not realpath: under a sanitizer config the compiler is a wrapper that finds its clang
# beside the link in the runfiles.
case "$COMPILER" in /*) ;; *) COMPILER="$PWD/$COMPILER" ;; esac
case "${GOO_RUNTIME_SIM:-/}" in /*) ;; *) export GOO_RUNTIME_SIM="$PWD/$GOO_RUNTIME_SIM" ;; esac
[ -x "$COMPILER" ] || die "no compiler at $COMPILER"
[ -s "$DIR/expected.txt" ] || die "no expected output in $DIR"

W="$(mktemp -d "${TEST_TMPDIR:-/tmp}/goo.XXXXXX")" || die "cannot make a directory"
trap 'rm -rf "$W"' EXIT

# build OUT OPTIONS... : floats.goo with the C file. CFLAGS_PROBE is for the self-test.
build() {
	local out="$1"; shift
	# C17 and not CSTD_PROBE: the TSan job of CI has gcc-13, which rejects -std=c23.
	# shellcheck disable=SC2086 # CC_PROBE and CFLAGS_PROBE can have more than one word
	$CC -std=c17 -O2 -Wall -Wextra -Werror ${CFLAGS_PROBE:-} -c -o "$W/floats.o" "$DIR/floats.c" >"$W/cc.log" 2>&1 \
		|| { cat "$W/cc.log" >&2; die "$CC cannot compile floats.c"; }
	"$COMPILER" build "$@" --link-flag "$W/floats.o" -o "$out" "$DIR/floats.goo" >"$W/goo.log" 2>&1 \
		|| { cat "$W/goo.log"; fail "$*: the compiler refused floats.goo"; }
}

# compare WHAT PROGRAM: the output of the program is the expected one.
compare() {
	"$2" >"$W/out" 2>"$W/err" </dev/null
	local rc=$?
	[ $rc -eq 0 ] || { head -c 600 "$W/err"; fail "$1: the program ended with status $rc"; }
	cmp -s "$W/out" "$DIR/expected.txt" || { diff "$DIR/expected.txt" "$W/out"; fail "$1: the output differs"; }
}

mode_run() {
	local level
	for level in 0 2; do
		build "$W/program$level" -O $level
		compare "-O$level" "$W/program$level"
	done
	echo "$SELF: run: PASS ($(wc -l <"$DIR/expected.txt") lines at -O0 and -O2)"
}

mode_sim() {
	local seed hash again
	unset GOO_SIM_PREEMPT_PPM GOO_SIM_WORKERS GOO_SIM_FAULTS GOO_SIM_STEP_LIMIT GOO_SIM_TIME_LIMIT_NS
	mkdir "$W/tr" || die "cannot make the trace directory"
	export GOO_SIM_TRACE_DIR="$W/tr" GOO_SIM_SEED
	build "$W/program" --sim --sim-allow-extern -O 2
	for seed in 1 2 3; do
		GOO_SIM_SEED=$seed
		compare "--sim, seed $seed" "$W/program"
		hash="$(trace_hash $seed)"
		compare "--sim, seed $seed again" "$W/program"
		again="$(trace_hash $seed)"
		[ -n "$hash" ] || fail "seed $seed gave no trace"
		[ "$hash" = "$again" ] || fail "seed $seed gave two schedules: $hash and $again"
		echo "$hash" >>"$W/hashes"
	done
	[ "$(sort -u "$W/hashes" | wc -l)" -gt 1 ] || fail "three seeds gave one schedule"
	echo "$SELF: sim: PASS (three seeds, two times each)"
}

trace_hash() {
	head -1 "$W/tr/$1.trace" | sed -n 's/.* hash=\([0-9a-f]*\) .*/\1/p'
	: >"$W/tr/$1.trace"
}

self_test() {
	local mode
	for mode in run sim; do
		CFLAGS_PROBE="-DRATIO=double" "$0" $mode >"$W/log" 2>&1
		local rc=$?
		[ $rc -eq 1 ] || { cat "$W/log"; fail "self-test: $mode has status $rc with a wrong C type, want 1"; }
		grep -q "the output differs" "$W/log" || { cat "$W/log"; fail "self-test: $mode went red for another reason"; }
		echo "    ok: $mode is red when C has double for float"
	done
	echo "$SELF: self-test: PASS"
}

case "${1:-}" in
	run) mode_run ;;
	sim) mode_sim ;;
	--self-test) self_test ;;
	*) die "usage: $0 run|sim|--self-test" ;;
esac
