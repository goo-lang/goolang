#!/usr/bin/env bash
# far_world_probe.sh: run the far_world fixture at world 1, 2, 4 and 8 over
# ipc:// via scripts/far-probe.sh. Every world must pass.
#
#   far_world_probe.sh              the gate
#   far_world_probe.sh --self-test  prove the gate can go RED
#
# The script builds the fixture with $COMPILER (bin/goo).
#
# The fixture contract is `<binary> far <rank> <urlBase> <world> [fault rank]`.
# `fault` is passed ONLY by --self-test.
#
# GOROUTINE PARKING (Task B8 of docs/superpowers/plans/2026-11-27-goroutine-
# parking.md, design 6.2). Each NNG send and receive sits between
# goo_sched_enter_blocking and goo_sched_exit_blocking, so a rank that waits
# for a peer does not hold a worker. The gate also runs worlds 1, 2, 4 and 8
# at GOMAXPROCS=2 and world 2 at GOMAXPROCS=1. Self-test part (d): a runtime
# whose enter and exit return at once (scripts/park_mutant.sh, relinked with
# GOO_RUNTIME) must turn world 2 at GOMAXPROCS=2 red by far-probe.sh's 30 s
# timeout, and a comment-only control archive through the same pipeline must
# stay green there.
#
# far-probe.sh puts its sockets under /tmp, not TMPDIR, because sun_path holds
# 107 bytes and refuses a longer path.
set -u
# Under Bazel this script runs as <runfiles>/_main/tests/probes/<target>, so
# the directory of $0 is not the tree: the runfiles root is.
if [ -n "${TEST_SRCDIR:-}" ]; then ROOT="$TEST_SRCDIR/${TEST_WORKSPACE:-_main}"; else ROOT="$(cd "$(dirname "$0")/.." && pwd)"; fi
cd "$ROOT" || exit 1
COMPILER="${COMPILER_PROBE:-${COMPILER:-bin/goo}}"
# shellcheck source=scripts/strip_asan_notice.sh
. "$ROOT/scripts/strip_asan_notice.sh" || exit 2
FIXTURE="examples/far_world_probe.goo"
W="$(mktemp -d)" || exit 1
trap 'rm -rf "$W"' EXIT
OUT="$W/out"
BIN="$W/far_world"
WORLDS="1 2 4 8"
PARK_ROWS="2:1 2:2 2:4 2:8 1:2"   # GOMAXPROCS:world

# Run one world. Output goes to the caller; the status is far-probe.sh's.
# RUN_MAXPROCS, when set, is the GOMAXPROCS of every rank.
run_world() { # binary world [fault rank]
  local bin="$1" world="$2"
  shift 2
  if [ -n "${RUN_MAXPROCS:-}" ]; then
    env GOMAXPROCS="$RUN_MAXPROCS" bash scripts/far-probe.sh "$bin" "$world" "$world" "$@"
  else
    bash scripts/far-probe.sh "$bin" "$world" "$world" "$@"
  fi
}

if ! $COMPILER -o "$BIN" "$FIXTURE" > "$W/cc" 2>&1; then
  echo "far-world-probe: FAIL ($FIXTURE did not build)"
  sed 's/^/    /' "$W/cc"
  exit 1
fi

if [ "${1:-}" = "--self-test" ]; then
  SELF="far-world-selftest"
  bad=0

  # control: no fault. Without it a broken fixture turns every case red
  # and reads as success.
  if run_world "$BIN" 4 > "$OUT" 2>&1; then
    echo "    ok: control (world 4, no fault) is GREEN"
  else
    echo "$SELF: FAIL (control is red, so the harness is broken)"
    sed 's/^/        /' "$OUT"
    exit 1
  fi

  # red_case <name> <world> <fault> <rank> <must-match> <must-not-match>
  # RED alone is not enough: the failure must name the right rank, so a
  # crash or a timeout cannot pass for the injected fault.
  red_case() {
    local name="$1" world="$2" fault="$3" rank="$4" want="$5" notwant="$6"
    if run_world "$BIN" "$world" "$fault" "$rank" > "$OUT" 2>&1; then
      echo "$SELF: FAIL (stayed green after: $name)"
      bad=1
      return
    fi
    strip_asan_notice "$OUT"
    if ! grep -qE "$want" "$OUT"; then
      echo "$SELF: FAIL ($name went red for the wrong reason; wanted /$want/)"
      sed 's/^/        /' "$OUT"
      bad=1
      return
    fi
    if [ -n "$notwant" ] && grep -qE "$notwant" "$OUT"; then
      echo "$SELF: FAIL ($name blamed a rank that had no fault; /$notwant/)"
      sed 's/^/        /' "$OUT"
      bad=1
      return
    fi
    echo "    ok: '$name' turns it RED, for the right reason"
  }

  red_case "world 4, rank 1 corrupts one cell" 4 value 1 \
    'rank 1 output not all-true' 'rank [023] output not all-true'
  red_case "world 4, rank 2 miscounts its rounds" 4 rounds 2 \
    'rank 2 output not all-true' 'rank [013] output not all-true'
  # The last rank gets world-1, so RunFar refuses its rank. The other rank
  # waits for a peer that never joins, which ends at far-probe's 30 s limit.
  red_case "world 2, rank 1 runs with world 1" 2 world 1 \
    'rank1 stderr: panic: lanes.RunFar: rank out of range' 'rank0 stderr'

  # (d) the handoff (Task B8): enter and exit as no-ops must hang world 2
  # at GOMAXPROCS=2, and a comment-only archive through the same pipeline
  # must not.
  CTL_SED='s|^void goo_sched_enter_blocking(void) {|& /* far-world control */|'
  NOH_SED='s|^void goo_sched_enter_blocking(void) {|& return;|; s|^void goo_sched_exit_blocking(void) {|& return;|'
  # park_bin <label> <sed> <count>: builds $W/<label>.bin, 0 on success.
  park_bin() {
    local label="$1" expr="$2" count="$3"
    if ! bash scripts/park_mutant.sh src/runtime/concurrency.c "$expr" "$count" "$W/$label.a" > "$W/$label.log" 2>&1; then
      echo "$SELF: FAIL ($label archive not built)"; sed 's/^/        /' "$W/$label.log"; return 1
    fi
    if ! GOO_RUNTIME="$W/$label.a" $COMPILER -o "$W/$label.bin" "$FIXTURE" > "$W/$label.cc" 2>&1; then
      echo "$SELF: FAIL ($label fixture not linked)"; sed 's/^/        /' "$W/$label.cc"; return 1
    fi
    return 0
  }
  if park_bin control "$CTL_SED" 1; then
    if RUN_MAXPROCS=2 run_world "$W/control.bin" 2 > "$OUT" 2>&1; then
      echo "    ok: control archive, world 2 at GOMAXPROCS=2 is GREEN"
    else
      echo "$SELF: FAIL (the control archive is red at world 2, GOMAXPROCS=2: the pipeline is broken)"
      sed 's/^/        /' "$OUT"; bad=1
    fi
  else
    bad=1
  fi
  if [ "$bad" -eq 0 ] && park_bin nohandoff "$NOH_SED" 2; then
    # The hang needs both workers to wait at the same time. On a processor that
    # other work holds, a run misses it by chance (11 of 320 runs on one or two
    # busy cores, 0 of 560 on a free machine), so a green run gets two more.
    green=0
    while [ "$green" -lt 3 ] && RUN_MAXPROCS=2 run_world "$W/nohandoff.bin" 2 > "$OUT" 2>&1; do
      green=$((green + 1))
    done
    if [ "$green" -eq 3 ]; then
      echo "$SELF: FAIL (stayed green three times with enter and exit as no-ops)"; bad=1
    elif grep -q 'nonzero exit or 30s timeout' "$OUT" && ! grep -q 'output not all-true' "$OUT"; then
      echo "    ok: enter and exit as no-ops hang world 2 at GOMAXPROCS=2 (far-probe timeout)"
    else
      echo "$SELF: FAIL (the no-handoff runtime went red for the wrong reason)"
      sed 's/^/        /' "$OUT"; bad=1
    fi
  fi

  if [ "$bad" -ne 0 ]; then exit 1; fi
  echo "$SELF: PASS (value fault, rounds fault, world disagreement all RED; the no-handoff runtime hangs world 2 at GOMAXPROCS=2; controls GREEN)"
  exit 0
fi

# Near mode: one process, no transport. Every line must say true.
if ! "$BIN" near > "$OUT" || [ ! -s "$OUT" ] || grep -vqx "true" "$OUT"; then
  echo "far-world-probe: FAIL (near mode diverged)"
  exit 1
fi
for w in $WORLDS; do
  if ! run_world "$BIN" "$w"; then
    echo "far-world-probe: FAIL (world $w)"
    exit 1
  fi
done
for row in $PARK_ROWS; do
  n="${row%%:*}"; w="${row##*:}"
  if ! RUN_MAXPROCS="$n" run_world "$BIN" "$w"; then
    echo "far-world-probe: FAIL (world $w at GOMAXPROCS=$n)"
    exit 1
  fi
done
echo "far-world-probe: PASS (worlds $WORLDS, and worlds 1, 2, 4, 8 at GOMAXPROCS=2 and world 2 at GOMAXPROCS=1, bit-identical to the serial reference)"
