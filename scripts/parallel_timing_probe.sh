#!/usr/bin/env bash
# parallel-timing probe: spmd-bench-probe and stencil-parallel-probe
# (Makefile recipes, deleted). One script holds both gates, because the two
# recipes were the same shell text with different program names. The gate name
# is the first argument.
#
# Each gate compiles two programs, runs them, and compares their output. One
# program does the work in 8 goroutines (spmd-bench: `go burn(...)`,
# stencil-parallel: lanes.Partition + lanes.Run). The other does the identical
# work serially. Both MUST print the same total, whatever the interleaving.
#
# Moved from the Make recipes. Every assertion is kept:
#   - each of the two compiles exits 0;
#   - each of the two runs exits 0;
#   - the two outputs are identical (`diff -u`).
# Additions (stricter than the recipes, R141): the output must not be empty,
# because two empty outputs are identical, and a program that prints nothing
# is not a measurement.
#
# Timing is REPORTED, never asserted, as in the recipes: wall-clock and CPU%
# lines are informational, and the machine may have fewer cores than the
# author's. The one exception is the opt-in gate, off by default. When the
# variable below holds a number, the probe also FAILS if
# serial-wall / 8lane-wall is less than that number:
#   spmd-bench-probe:        SPMD_BENCH_ASSERT_SPEEDUP=<factor>
#   stencil-parallel-probe:  LANES_BENCH_ASSERT_SPEEDUP=<factor>
# Under Bazel, pass it with --test_env, for example:
#   tools/bazel_local.sh test //tests/probes:spmd_bench_probe \
#       --test_env=SPMD_BENCH_ASSERT_SPEEDUP=2 --test_output=all
# Wall-clock ratios are too noisy for a correctness gate, which is why this is
# opt-in and the Bazel targets never set it. Measured by the author of the
# recipe (32-core machine, docs/spmd-harness.md): 787% CPU, about 6.2x for
# spmd-bench, and about 7.6x for stencil-parallel. These numbers vary.
#
# Timing detection is portable and best-effort, in three tiers:
# `/usr/bin/time -v` (GNU, reports Percent of CPU), `/usr/bin/time -l`
# (BSD, one line of real/user/sys), and the shell `time` builtin (no CPU%,
# reported as "n/a"). Wall-clock is measured independently with `date +%s.%N`
# deltas, so it does not depend on the tier.
#
# --self-test proves THIS script can go red, for both gate names (the name
# picks the opt-in variable). A stub compiler writes a program that prints 42
# and stays green (the control). Each of the other stubs breaks one thing the
# probe checks and must turn the script red. Without the control, a broken
# harness reads as success. The stub programs run for milliseconds, so the
# self-test does not time the real programs, and it never compiles the sources.
#
# usage: parallel_timing_probe.sh GATE 8LANE.goo SERIAL.goo
#        parallel_timing_probe.sh --self-test 8LANE.goo SERIAL.goo
#        GATE is spmd-bench-probe or stencil-parallel-probe
#        (COMPILER and GOO_RUNTIME in the env)
set -u

SELF_TEST=0
if [ "${1:-}" = "--self-test" ]; then SELF_TEST=1; shift; GATE=self-test
else
    GATE="${1:-}"
    case "$GATE" in
        spmd-bench-probe)       SPEEDUP_VAR=SPMD_BENCH_ASSERT_SPEEDUP ;;
        stencil-parallel-probe) SPEEDUP_VAR=LANES_BENCH_ASSERT_SPEEDUP ;;
        *) echo "parallel-timing-probe: FAIL (unknown gate '$GATE')"; exit 1 ;;
    esac
    shift
fi
fail() { echo "$GATE: FAIL ($1)"; exit 1; }

# Under Bazel $0 is the test wrapper, so the root of the runfiles comes from
# TEST_SRCDIR. Under a hand run it is above scripts/.
if [ -n "${TEST_SRCDIR:-}" ]; then
    ROOT="$TEST_SRCDIR/${TEST_WORKSPACE:-_main}"
else
    ROOT="$(cd "$(dirname "$0")/.." && pwd)"
fi
COMPILER="${COMPILER:-$ROOT/bin/goo}"
[ -x "$COMPILER" ] || fail "compiler not found at $COMPILER (run 'make')"
COMPILER="$(cd "$(dirname "$COMPILER")" && pwd)/$(basename "$COMPILER")"
GOO_RUNTIME="${GOO_RUNTIME:-$ROOT/lib/libgoo_runtime.a}"
[ -r "$GOO_RUNTIME" ] || fail "runtime archive not found at $GOO_RUNTIME"
GOO_RUNTIME="$(cd "$(dirname "$GOO_RUNTIME")" && pwd)/$(basename "$GOO_RUNTIME")"
export GOO_RUNTIME
# stencil-parallel imports "lanes", which lives in goostd/.
[ -d "$ROOT/goostd" ] || fail "no goostd/ under $ROOT"
export GOOROOT="${GOOROOT:-$ROOT}"

SRC_8LANE="${1:-}"
SRC_SERIAL="${2:-}"
[ -r "$SRC_8LANE" ] || fail "8-lane source '$SRC_8LANE' is not readable"
[ -r "$SRC_SERIAL" ] || fail "serial source '$SRC_SERIAL' is not readable"
SRC_8LANE="$(cd "$(dirname "$SRC_8LANE")" && pwd)/$(basename "$SRC_8LANE")"
SRC_SERIAL="$(cd "$(dirname "$SRC_SERIAL")" && pwd)/$(basename "$SRC_SERIAL")"

if [ "$SELF_TEST" -eq 1 ]; then
    SW="$(mktemp -d "${TEST_TMPDIR:-/tmp}/selftest.XXXXXX")" || fail "no scratch directory"
    trap 'rm -rf "$SW"' EXIT
    # stub BODY: a compiler that runs BODY. The shell variables $out and $src
    # hold the -o path and the source path. The stub writes a program at $out.
    stub() {
        { echo '#!/usr/bin/env bash'
          echo 'out=; src=; while [ $# -gt 0 ]; do case "$1" in -o) out="$2"; shift 2 ;; *) src="$1"; shift ;; esac; done'
          printf '%s\n' "$1"; } > "$SW/goo"
        chmod +x "$SW/goo"
    }
    run() {  # run [VAR=VALUE ...]
        env -u SPMD_BENCH_ASSERT_SPEEDUP -u LANES_BENCH_ASSERT_SPEEDUP "$@" \
            COMPILER="$SW/goo" "$0" "$G" "$SRC_8LANE" "$SRC_SERIAL" >"$SW/out.log" 2>&1
    }
    expect_red() {  # expect_red WHAT [VAR=VALUE ...]
        what="$1"; shift
        if run "$@"; then echo "$SELF: FAIL (stayed green after: $what)"
            sed 's/^/        /' "$SW/out.log"; exit 1
        else echo "    ok: '$what' turns it red"; fi
    }
    GOOD='printf "#!/bin/sh\necho 42\n" > "$out"; chmod +x "$out"'

    for G in spmd-bench-probe stencil-parallel-probe; do
    SELF="$G --self-test"
    case "$G" in
        spmd-bench-probe)       SPEEDUP_VAR=SPMD_BENCH_ASSERT_SPEEDUP ;;
        stencil-parallel-probe) SPEEDUP_VAR=LANES_BENCH_ASSERT_SPEEDUP ;;
    esac

    stub "$GOOD"
    if run; then echo "    ok: control (both programs print 42) is GREEN"
    else echo "$SELF: FAIL (control already red -- the harness is broken, not the tree)"
         sed 's/^/        /' "$SW/out.log"; exit 1; fi

    stub 'exit 1'
    expect_red 'a compiler that always fails'

    # Only one compile fails: each compile is checked on its own.
    stub 'case "$src" in *serial*) exit 1 ;; esac
'"$GOOD"
    expect_red 'a serial compile that fails'

    stub 'case "$src" in *8lane*) exit 1 ;; esac
'"$GOOD"
    expect_red 'an 8-lane compile that fails'

    stub 'case "$src" in *serial*) printf "#!/bin/sh\necho 43\n" > "$out" ;;
*) printf "#!/bin/sh\necho 42\n" > "$out" ;; esac; chmod +x "$out"'
    expect_red 'two programs that print different totals'

    stub 'printf "#!/bin/sh\necho 42\nexit 3\n" > "$out"; chmod +x "$out"'
    expect_red 'programs that exit 3 after the same output'

    # Only the serial program fails, after the right output. The 8-lane run
    # is checked first, so the case above cannot tell whether the serial run
    # is checked at all.
    stub 'case "$src" in *serial*) printf "#!/bin/sh\necho 42\nexit 3\n" > "$out" ;;
*) printf "#!/bin/sh\necho 42\n" > "$out" ;; esac; chmod +x "$out"'
    expect_red 'a serial program that exits 3 after the right output'

    stub 'printf "#!/bin/sh\nexit 0\n" > "$out"; chmod +x "$out"'
    expect_red 'two programs that print nothing'

    # The programs take about the same time, so a gate that asks for 1000x
    # must fail. This proves the opt-in gate reads its own result.
    stub "$GOOD"
    expect_red 'a speedup gate that the programs cannot meet' "$SPEEDUP_VAR=1000"
    # A met gate must stay green. The factor is low, because the stub programs
    # run in about the same time.
    if run "$SPEEDUP_VAR=0.001"; then echo "    ok: a speedup gate that is met stays GREEN"
    else echo "$SELF: FAIL (a met speedup gate turned red)"
         sed 's/^/        /' "$SW/out.log"; exit 1; fi
    echo "$SELF: PASS"
    done
    exit 0
fi

W="$(mktemp -d "${TEST_TMPDIR:-/tmp}/ptp.XXXXXX")" || fail "no scratch directory"
trap 'rm -rf "$W"' EXIT
echo "=== $GATE: CPU-bound parallelism proof (8-lane vs serial) ==="

compile() {  # compile NAME SRC
    "$COMPILER" -o "$W/$1" "$2" >"$W/$1.cerr" 2>&1
    rc=$?
    if [ "$rc" -ne 0 ]; then cat "$W/$1.cerr"; fail "$1 compile rc=$rc"; fi
}
compile 8lane "$SRC_8LANE"
compile serial "$SRC_SERIAL"

TIME_MODE=none
if [ -x /usr/bin/time ] && /usr/bin/time -v true >/dev/null 2>&1; then TIME_MODE=gnu
elif [ -x /usr/bin/time ] && /usr/bin/time -l true >/dev/null 2>&1; then TIME_MODE=bsd
fi
echo "$GATE: timing method = $TIME_MODE (report-only, never a pass/fail threshold)"

# run_timed NAME: runs "$W/NAME", writes NAME.out and NAME.time, sets WALL.
run_timed() {
    t0=$(date +%s.%N)
    if [ "$TIME_MODE" = "gnu" ]; then
        /usr/bin/time -v "$W/$1" > "$W/$1.out" 2> "$W/$1.time"; rc=$?
    elif [ "$TIME_MODE" = "bsd" ]; then
        /usr/bin/time -l "$W/$1" > "$W/$1.out" 2> "$W/$1.time"; rc=$?
    else
        { time "$W/$1" > "$W/$1.out"; } 2> "$W/$1.time"; rc=$?
    fi
    t1=$(date +%s.%N)
    if [ "$rc" -ne 0 ]; then cat "$W/$1.time"; fail "$1 run rc=$rc"; fi
    WALL=$(awk -v a="$t0" -v b="$t1" 'BEGIN{printf "%.3f", b-a}')
}
run_timed 8lane; wall_8lane="$WALL"
run_timed serial; wall_serial="$WALL"

if ! diff -u "$W/8lane.out" "$W/serial.out"; then
    fail "8-lane and serial outputs differ -- not deterministic"
fi
[ -s "$W/8lane.out" ] || fail "both programs printed nothing"

cpu_of() {  # cpu_of NAME: Percent of CPU, or empty
    if [ "$TIME_MODE" = "gnu" ]; then
        grep -F "Percent of CPU this job got" "$W/$1.time" | grep -oE '[0-9]+%'
    elif [ "$TIME_MODE" = "bsd" ]; then
        awk '{for(i=1;i<=NF;i++){if($i=="real")r=$(i-1); if($i=="user")u=$(i-1); if($i=="sys")s=$(i-1)}} END{if(r>0) printf "%.0f%%", (u+s)/r*100}' "$W/$1.time"
    fi
}
cpu_8lane="$(cpu_of 8lane)"; cpu_serial="$(cpu_of serial)"
[ -n "$cpu_8lane" ] || cpu_8lane="n/a"
[ -n "$cpu_serial" ] || cpu_serial="n/a"
echo "$GATE: REPORT 8-lane  wall=${wall_8lane}s cpu=$cpu_8lane"
echo "$GATE: REPORT serial  wall=${wall_serial}s cpu=$cpu_serial"
speedup=$(awk -v s="$wall_serial" -v p="$wall_8lane" 'BEGIN{if (p>0) printf "%.2f", s/p; else print "n/a"}')
echo "$GATE: REPORT speedup (serial-wall / 8lane-wall) = ${speedup}x (informational only, never a pass/fail threshold)"

want="${!SPEEDUP_VAR:-}"
if [ -n "$want" ]; then
    ok=$(awk -v got="$speedup" -v want="$want" 'BEGIN{print (got+0 >= want+0) ? 1 : 0}')
    if [ "$ok" != "1" ]; then
        fail "$SPEEDUP_VAR=$want not met: got ${speedup}x"
    fi
    echo "$GATE: speedup gate PASS (${speedup}x >= ${want}x)"
fi
echo "$GATE: PASS (8-lane and serial compiled, ran, and produced bit-identical output)"
