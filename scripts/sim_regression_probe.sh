#!/usr/bin/env bash
# sim_regression_probe.sh: three gates of the final fix wave of the hybrid
# quantum replay branch. One script, one mode for each claim:
#
#   alloca   tests/sim_cli/loop_scratch.goo compiled with --emit-llvm has no
#            alloca outside the entry block of any function (the checker is
#            tests/sim_cli/alloca_in_entry.py). An alloca in a loop body takes
#            new stack on each iteration, and the 256 KiB simulator stack, or
#            the 1 MiB goroutine stack, overflows.
#   qtests   `goo test goostd/quantum` and `goo test --sim --seeds=3
#            goostd/quantum` both exit 0 and print their summary lines
#            (`ok`, and `sim: 3 seeds: 3 pass`). The package tests ran in no
#            gate before.
#   guard    a --sim binary that recurses 2,500 and 100,000 frames deep on
#            main dies of SIGSEGV on the guard page under
#            its stack (exit 139) and prints no result. Without the guard
#            page 2,500 frames printed their result (measured 2026-12-12):
#            the overflow overwrote memory below the stack, and 1,500 frames
#            ended in an assert (exit 134). A control run of 500 frames must
#            still print its result, so a gate that crashes every run cannot
#            pass.
#   --self-test  the checks of every mode on canned results. No compiler.
#
# Usage: scripts/sim_regression_probe.sh alloca|qtests|guard
#        scripts/sim_regression_probe.sh --self-test
#
# Exit: 0 pass, 1 the gate is red (a FAIL line says why), 2 the probe's own
# tool failure (usage, a missing tool, a build that failed).
set -u
# A core file of the SIGSEGV that the guard mode provokes is noise.
ulimit -c 0 2>/dev/null

PROBE="sim-regression-probe"
if [ -n "${TEST_SRCDIR:-}" ]; then
	ROOT="$TEST_SRCDIR/${TEST_WORKSPACE:-_main}"
else
	ROOT="$(cd "$(dirname "$0")/.." && pwd)"
fi
COMPILER="${COMPILER:-$ROOT/bin/goo}"
SIMCLI="${SR_SIMCLI:-$ROOT/tests/sim_cli}"
# The resolver finds the quantum package under GOOROOT/goostd.
export GOOROOT="${GOOROOT:-$ROOT}"

QTEST_DIR="goostd/quantum"
# The deep depth is far past the stack; the shallow one is just past it, which
# is the depth that silently corrupted memory before the guard page.
GUARD_DEPTHS="2500 100000"
GUARD_CONTROL_DEPTH=500
GUARD_EXIT=139

die() { echo "$PROBE: TOOL FAILURE: $*" >&2; exit 2; }
red() { echo "$PROBE: FAIL: $*"; }

# ---------------------------------------------------------------------------
# The checks read files and numbers only, so --self-test can feed them canned
# runs.
# ---------------------------------------------------------------------------

# The checker runs as `python3 -I CHECKER IR`.
check_alloca() { # python-checker ir
	local checker="$1" ir="$2" out rc
	[ -s "$ir" ] || { red "alloca: the IR file is missing or empty"; return 1; }
	grep -q '^define ' "$ir" || { red "alloca: the IR holds no function definition"; return 1; }
	out=$(python3 -I "$checker" "$ir" 2>&1)
	rc=$?
	if [ "$rc" -ne 0 ]; then
		red "alloca: an alloca lies outside the entry block (checker exit $rc): $(printf '%s' "$out" | head -n 3 | tr '\n' '|')"
		return 1
	fi
	return 0
}

# $1 label, $2 exit code, $3 file with stdout and stderr, $4 want summary regex
check_qtest_run() { # label code out want
	local label="$1" code="$2" out="$3" want="$4"
	if [ "$code" != "0" ]; then
		red "qtests: $label exited $code, want 0: $(head -c 300 "$out" | tr '\n' '|')"
		return 1
	fi
	if ! grep -Eq "$want" "$out"; then
		red "qtests: $label printed no line that matches /$want/: $(head -c 300 "$out" | tr '\n' '|')"
		return 1
	fi
	if grep -Eq '^--- FAIL|^FAIL' "$out"; then
		red "qtests: $label printed a FAIL line"
		return 1
	fi
	return 0
}

# One guard run: exit code and stdout of a binary that recursed to a depth.
check_guard_overflow() { # depth code out
	local depth="$1" code="$2" out="$3"
	if grep -q '^result' "$out"; then
		red "guard: depth $depth printed a result ($(head -c 60 "$out" | tr '\n' '|')): the overflow did not end the run"
		return 1
	fi
	if [ "$code" != "$GUARD_EXIT" ]; then
		red "guard: depth $depth exited $code, want $GUARD_EXIT (SIGSEGV on the guard page)"
		return 1
	fi
	return 0
}

check_guard_control() { # label depth code out
	local label="$1" depth="$2" code="$3" out="$4"
	if [ "$code" != "0" ] || ! grep -qx "result $depth" "$out"; then
		red "guard: the control depth $label gave exit $code and $(head -c 60 "$out" | tr '\n' '|'), want exit 0 and 'result $depth'"
		return 1
	fi
	return 0
}

# ---------------------------------------------------------------------------
# --self-test
# ---------------------------------------------------------------------------
if [ "${1:-}" = "--self-test" ]; then
	SELF="$PROBE --self-test"
	W="$(mktemp -d)" || die "mktemp -d failed"
	trap 'rm -rf "$W"' EXIT
	fails=0
	expect() { # label want-rc rc
		if [ "$3" -eq "$2" ]; then echo "    ok: $1"; else echo "$SELF: FAIL: $1 (rc $3, want $2)"; fails=$((fails+1)); fi
	}
	CHECKER="$SIMCLI/alloca_in_entry.py"
	[ -f "$CHECKER" ] || die "checker $CHECKER not found"
	printf 'define void @f() {\nentry:\n  %%a = alloca i64\n  br label %%b\nb:\n  ret void\n}\n' >"$W/good.ll"
	printf 'define void @f() {\nentry:\n  br label %%b\nb:\n  %%a = alloca i64\n  ret void\n}\n' >"$W/bad.ll"
	: >"$W/empty.ll"
	printf 'declare void @g()\n' >"$W/nodef.ll"
	check_alloca "$CHECKER" "$W/good.ll" >/dev/null; expect "alloca: entry-block alloca is green" 0 $?
	check_alloca "$CHECKER" "$W/bad.ll" >/dev/null; expect "alloca: loop-body alloca is red" 1 $?
	check_alloca "$CHECKER" "$W/empty.ll" >/dev/null; expect "alloca: empty IR is red" 1 $?
	check_alloca "$CHECKER" "$W/nodef.ll" >/dev/null; expect "alloca: IR with no function is red" 1 $?
	printf 'ok\n' >"$W/q_ok"; printf 'sim: 3 seeds: 3 pass\nok\n' >"$W/q_sim"
	printf -- '--- FAIL: TestX (0.00s)\nFAIL\n' >"$W/q_fail"; : >"$W/q_empty"
	check_qtest_run plain 0 "$W/q_ok" '^ok$' >/dev/null; expect "qtests: ok run is green" 0 $?
	check_qtest_run sim 0 "$W/q_sim" '^sim: 3 seeds: 3 pass$' >/dev/null; expect "qtests: sim run is green" 0 $?
	check_qtest_run plain 1 "$W/q_fail" '^ok$' >/dev/null; expect "qtests: exit 1 is red" 1 $?
	check_qtest_run plain 0 "$W/q_empty" '^ok$' >/dev/null; expect "qtests: no summary line is red" 1 $?
	check_qtest_run sim 0 "$W/q_ok" '^sim: 3 seeds: 3 pass$' >/dev/null; expect "qtests: a run with no sim summary is red" 1 $?
	printf 'result 2500\n' >"$W/g_res"; : >"$W/g_none"
	check_guard_overflow 2500 139 "$W/g_none" >/dev/null; expect "guard: exit 139 with no result is green" 0 $?
	check_guard_overflow 2500 0 "$W/g_res" >/dev/null; expect "guard: a printed result is red" 1 $?
	check_guard_overflow 2500 139 "$W/g_res" >/dev/null; expect "guard: a result printed before a crash is red" 1 $?
	check_guard_overflow 2500 134 "$W/g_none" >/dev/null; expect "guard: exit 134 (assert) is red" 1 $?
	check_guard_overflow 2500 0 "$W/g_none" >/dev/null; expect "guard: exit 0 with no result is red" 1 $?
	printf 'result 500\n' >"$W/g_ctl"
	check_guard_control t 500 0 "$W/g_ctl" >/dev/null; expect "guard control: result 500 is green" 0 $?
	check_guard_control t 500 139 "$W/g_none" >/dev/null; expect "guard control: a crash is red" 1 $?
	if [ "$fails" -ne 0 ]; then echo "$SELF: $fails check(s) failed"; exit 1; fi
	echo "$SELF: PASS"
	exit 0
fi

# ---------------------------------------------------------------------------
# The runs. These read the compiler and the machine.
# ---------------------------------------------------------------------------
[ -x "$COMPILER" ] || die "compiler not found at $COMPILER"
command -v python3 >/dev/null 2>&1 || die "python3 is not on PATH (a missing tool fails the gate, it never skips)"
W="$(mktemp -d)" || die "mktemp -d failed"
trap 'rm -rf "$W"' EXIT

mode_alloca() {
	"$COMPILER" --emit-llvm -o "$W/loop_scratch.ll" "$SIMCLI/loop_scratch.goo" >"$W/emit.log" 2>&1 </dev/null \
		|| { sed 's/^/    /' "$W/emit.log"; die "--emit-llvm of loop_scratch.goo failed"; }
	check_alloca "$SIMCLI/alloca_in_entry.py" "$W/loop_scratch.ll"
}

mode_qtests() {
	local rc=0 code
	# A package directory is a path relative to GOOROOT, so run from there.
	cd "$ROOT" || die "cannot enter $ROOT"
	"$COMPILER" test "$QTEST_DIR" >"$W/plain.out" 2>&1 </dev/null; code=$?
	check_qtest_run "goo test $QTEST_DIR" "$code" "$W/plain.out" '^ok$' || rc=1
	"$COMPILER" test --sim --seeds=3 --trace-dir="$W/tr" "$QTEST_DIR" >"$W/sim.out" 2>&1 </dev/null; code=$?
	check_qtest_run "goo test --sim --seeds=3 $QTEST_DIR" "$code" "$W/sim.out" '^sim: 3 seeds: 3 pass$' || rc=1
	return "$rc"
}

mode_guard() {
	local depth code rc=0
	# The verdict is the exit status of a SIGSEGV. A sanitizer runtime in the
	# program would catch the signal and exit with its own status.
	export ASAN_OPTIONS="${ASAN_OPTIONS:+$ASAN_OPTIONS:}handle_segv=0"
	export UBSAN_OPTIONS="${UBSAN_OPTIONS:+$UBSAN_OPTIONS:}handle_segv=0"
	"$COMPILER" build --sim -o "$W/so" "$SIMCLI/stack_overflow.goo" >"$W/build.log" 2>&1 </dev/null \
		|| { sed 's/^/    /' "$W/build.log"; die "goo build --sim of stack_overflow.goo failed"; }
	mkdir -p "$W/tr"
	GOO_SIM_SEED=1 GOO_SIM_TRACE_DIR="$W/tr" "$W/so" "$GUARD_CONTROL_DEPTH" >"$W/ctl.out" 2>"$W/ctl.err" </dev/null; code=$?
	check_guard_control "$GUARD_CONTROL_DEPTH" "$GUARD_CONTROL_DEPTH" "$code" "$W/ctl.out" || rc=1
	for depth in $GUARD_DEPTHS; do
		GOO_SIM_SEED=1 GOO_SIM_TRACE_DIR="$W/tr" "$W/so" "$depth" >"$W/o.out" 2>"$W/o.err" </dev/null; code=$?
		check_guard_overflow "$depth" "$code" "$W/o.out" || rc=1
	done
	return "$rc"
}

case "${1:-}" in
alloca)  mode_alloca ;;
qtests)  mode_qtests ;;
guard)   mode_guard ;;
*) die "usage: $0 alloca|qtests|guard|--self-test" ;;
esac
rc=$?
if [ "$rc" -eq 0 ]; then echo "$PROBE: ${1:-}: PASS"; else echo "$PROBE: ${1:-}: FAIL"; fi
exit "$rc"
