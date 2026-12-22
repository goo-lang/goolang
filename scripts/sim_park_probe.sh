#!/usr/bin/env bash
# sim-park-probe — the park shapes of design 6.4 under the deterministic
# simulator (design 6.7; Task B6 of
# docs/superpowers/plans/2026-11-27-goroutine-parking.md).
#
# THE GATE is //tests/sim:sim_park_run: park_lost_wake_stress built against the
# simulator and run through scripts/sim_probe.sh at seeds 1..128 with
# GOMAXPROCS=2. With no argument the program runs every shape of
# tests/concurrency/park_lost_wake_stress.c in turn (ping-pong, fan-in, close
# with parked receivers, select S1 on buffered and unbuffered channels, and the
# three sync.Mutex shapes), at the sim sizes of that file. sim_probe.sh replays
# every seed that does not pass and requires a byte-identical trace.
#
# THIS SCRIPT is the self-test of that gate.
#
# Usage: scripts/sim_park_probe.sh --self-test
#
# TEETH. --self-test:
#   (a) mutant EARLY_UNLOCK (the sed of Task B2, the one that
#       scripts/park_lost_wake_probe.sh uses): goo_sched_park releases the
#       wait-list lock BEFORE the swap saves the context. The mutant sim
#       archive is a copy of the shipped one (libgoo_runtime_sim.a) in which
#       the sed'ed concurrency.c, compiled with the runtime flags, replaces the
#       scheduler's member. The archive also holds sim_main, the process entry
#       that calls the program's renamed main. At
#       least one of seeds 1..MUT_SEEDS (128) must not pass, and the first such
#       seed must replay with the same exit status and a byte-identical trace.
#   (b) control: the tracked concurrency.c through the SAME pipeline must
#       pass seeds 1..CTL_SEEDS (32). Without it, a broken pipeline turns (a)
#       red and reads as success.
# The self-test clears every GOO_SIM_* variable and the two test hooks first, so
# an ambient value cannot turn a verdict. The compiler is CC_PROBE (gcc).
#
# Exit: 0 PASS, 1 FAIL, 2 a tool failure (a build or a broken pipeline).
set -u

PROBE="sim-park-probe"
# Under Bazel this script runs as <runfiles>/_main/tests/probes/<target>, so
# the directory of $0 is not the tree: the runfiles root is.
if [ -n "${TEST_SRCDIR:-}" ]; then ROOT="$TEST_SRCDIR/${TEST_WORKSPACE:-_main}"; else ROOT="$(cd "$(dirname "$0")/.." && pwd)"; fi
cd "$ROOT" || exit 2
ulimit -c 0   # a mutant's SIGABRT must not store a core per seed

PROGRAM="park_lost_wake_stress"
MUT_SEEDS=128
CTL_SEEDS=32
GATE_MAXPROCS=2
SCHED_SRC="src/runtime/concurrency.c"
TEST_SRC="tests/concurrency/$PROGRAM.c"
SIM_LIB="${GOO_RUNTIME_SIM:-lib/libgoo_runtime_sim.a}"
CC_="${CC_PROBE:-gcc}"
# The runtime flags of scripts/sim_probe.sh (RT_CFLAGS there).
RT_CFLAGS="-std=c23 -g -D_GNU_SOURCE -I. -Iinclude -Isrc/runtime -include include/xalloc.h -include include/goo_assert.h"
EARLY_SED='s|tls->park_unlock = lk;|goo_mutex_unlock(lk); tls->park_unlock = NULL;|'

tool_failure() { echo "$PROBE: TOOL FAILURE $*"; exit 2; }

# $1 source of concurrency.c, $2 work dir, $3 out binary. 0 built.
build_with_sched() {
    local src="$1" w="$2" out="$3" before after member
    mkdir -p "$w/x" || return 1
    # shellcheck disable=SC2086  # RT_CFLAGS and CC_ are word-split on purpose
    $CC_ $RT_CFLAGS -c "$src" -o "$w/concurrency.o" 2>"$w/cc.err" || return 1
    # The Bazel archive is read-only, and ar rewrites the copy in place.
    { cp "$SIM_LIB" "$w/lib.a" && chmod u+w "$w/lib.a"; } || return 1
    # Bazel names the member concurrency.pic.o, the Make rules concurrency.o.
    member="$(ar t "$w/lib.a" | grep -xE 'concurrency(\.pic)?\.o')"
    [ "$member" = concurrency.o ] || mv "$w/concurrency.o" "$w/$member" || return 1
    before="$(ar t "$w/lib.a" | wc -l)"
    ar -Dr "$w/lib.a" "$w/$member" || return 1
    after="$(ar t "$w/lib.a" | wc -l)"
    [ "$before" -eq "$after" ] || { echo "    the swap ADDED a member ($before -> $after)" >"$w/cc.err"; return 1; }
    (cd "$w/x" && ar x "../lib.a" "$member") || return 1
    cmp -s "$w/x/$member" "$w/$member" || {
        echo "    the archive's $member is not the one compiled here" >"$w/cc.err"; return 1; }
    # The flags of the Makefile's build/sim/% rule for tests/concurrency.
    # shellcheck disable=SC2086
    $CC_ -std=c23 -D_GNU_SOURCE -DGOO_SIM_BUILD -Iinclude -I. -Dmain=goo_sim_program_main \
        "$TEST_SRC" "$w/lib.a" -lm -o "$out" 2>>"$w/cc.err"
}

# $1 binary, $2 seed, $3 trace dir: the simulator's exit status in RC.
run_seed() {
    # The braces take the shell's own "Aborted" line for a mutant's SIGABRT;
    # the program's stderr is in $3/$2.err.
    { GOMAXPROCS="$GATE_MAXPROCS" GOO_SIM_SEED="$2" GOO_SIM_TRACE_DIR="$3" \
        "$1" >"$3/$2.out" 2>"$3/$2.err"; RC=$?; } 2>/dev/null
}

# $1 binary, $2 first seed, $3 last seed, $4 trace dir. Sets PASSES, FIRST_BAD
# (the first seed that did not pass, or ""), FIRST_RC and the HEADER of its
# trace. Stops at the first seed that does not pass.
run_until_bad() {
    local bin="$1" seed
    PASSES=0; FIRST_BAD=""; FIRST_RC=""; HEADER=""
    for ((seed = $2; seed <= $3; seed++)); do
        run_seed "$bin" "$seed" "$4"
        if [ "$RC" -ne 0 ]; then
            FIRST_BAD="$seed"; FIRST_RC="$RC"
            [ -f "$4/$seed.trace" ] && IFS= read -r HEADER < "$4/$seed.trace"
            return 0
        fi
        if [ ! -f "$4/$seed.trace" ] || ! head -1 "$4/$seed.trace" | grep -q ' verdict=pass '; then
            tool_failure "seed $seed of $bin exited 0 without a trace that says verdict=pass"
        fi
        rm -f "$4/$seed.trace" "$4/$seed.out" "$4/$seed.err"
        PASSES=$((PASSES + 1))
    done
}

[ "$#" -eq 1 ] && [ "$1" = "--self-test" ] || tool_failure "usage: $0 --self-test"
for v in $(compgen -e); do
    case "$v" in GOO_SIM_*|GOO_TEST_WAKE_DELAY_NS|GOO_TEST_PARK_DELAY_NS) unset "$v" ;; esac
done
[ -r "$SIM_LIB" ] || tool_failure "cannot read $SIM_LIB (run make lexer)"
SELF="$PROBE --self-test"
W="$(mktemp -d "${TMPDIR:-/tmp}/sim-park-self.XXXXXX")" || tool_failure "mktemp failed"
rc=0
before="$(sha256sum "$SCHED_SRC" | cut -d' ' -f1)"
sed "$EARLY_SED" "$SCHED_SRC" > "$W/concurrency.c"
[ "$(diff "$SCHED_SRC" "$W/concurrency.c" | grep -c '^>')" -eq 1 ] || {
    echo "  SELF-TEST BROKEN -- the EARLY_UNLOCK sed no longer changes exactly one line of $SCHED_SRC"
    exit 2; }
build_with_sched "$SCHED_SRC" "$W/ctl" "$W/ctl_bin" || {
    sed 's/^/    /' "$W/ctl/cc.err"; tool_failure "the control build failed"; }
build_with_sched "$W/concurrency.c" "$W/mut" "$W/mut_bin" || {
    sed 's/^/    /' "$W/mut/cc.err"; tool_failure "the mutant build failed"; }
cmp -s "$W/ctl_bin" "$W/mut_bin" && tool_failure "the mutant binary equals the control binary"
[ "$before" = "$(sha256sum "$SCHED_SRC" | cut -d' ' -f1)" ] || tool_failure "tracked $SCHED_SRC was modified"

echo "--- (b) control: the tracked runtime through the mutant's pipeline, seeds 1..$CTL_SEEDS -> MUST pass ---"
mkdir -p "$W/ctl_trace"
run_until_bad "$W/ctl_bin" 1 "$CTL_SEEDS" "$W/ctl_trace"
if [ -n "$FIRST_BAD" ]; then
    echo "  CONTROL FAILED -- seed $FIRST_BAD exit $FIRST_RC: $(head -c 300 "$W/ctl_trace/$FIRST_BAD.err")"
    echo "  The pipeline is broken, not the tree."
    rc=1
else
    echo "    ok: $PASSES of $CTL_SEEDS seeds pass"
fi

echo "--- (a) EARLY_UNLOCK mutant, seeds 1..$MUT_SEEDS -> a seed MUST fail, and its replay MUST be identical ---"
mkdir -p "$W/mut_trace" "$W/mut_replay"
t0="$(date +%s%N)"
run_until_bad "$W/mut_bin" 1 "$MUT_SEEDS" "$W/mut_trace"
if [ -z "$FIRST_BAD" ]; then
    echo "  MUTANT STAYED GREEN -- all $MUT_SEEDS seeds pass. STOP (plan Task B6 Step 2): report the seed range."
    rc=1
elif [ ! -f "$W/mut_trace/$FIRST_BAD.trace" ]; then
    echo "  MUTANT seed $FIRST_BAD exit $FIRST_RC wrote no trace, so it cannot replay"
    rc=1
else
    k="$FIRST_BAD"; first_rc="$FIRST_RC"
    echo "    first failing seed $k after $PASSES passes, exit $first_rc, $(( ($(date +%s%N) - t0) / 1000000 )) ms"
    echo "    stderr: $(head -n 1 "$W/mut_trace/$k.err")"
    echo "    header: $HEADER"
    run_seed "$W/mut_bin" "$k" "$W/mut_replay"
    if [ "$RC" -ne "$first_rc" ]; then
        echo "  MUTANT REPLAY of seed $k exited $RC, the first run $first_rc"
        rc=1
    elif ! cmp -s "$W/mut_trace/$k.trace" "$W/mut_replay/$k.trace"; then
        echo "  MUTANT REPLAY of seed $k wrote a different trace"
        rc=1
    else
        echo "    ok: seed $k replays with exit $RC and a byte-identical trace"
    fi
fi

if [ "$rc" -ne 0 ]; then
    echo "$SELF: FAIL (work dir kept: $W)"
    exit 1
fi
rm -rf "$W"
echo "$SELF: PASS (EARLY_UNLOCK red at seed $k with an identical replay, control green on seeds 1..$CTL_SEEDS; cc '$CC_'; GOMAXPROCS=$GATE_MAXPROCS)"
exit 0
