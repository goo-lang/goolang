#!/usr/bin/env bash
# far_world_probe.sh: run the far_world fixture at world 1, 2, 4 and 8 over
# ipc:// via scripts/far-probe.sh. Every world must pass.
#
#   far_world_probe.sh <binary>              the gate
#   far_world_probe.sh --self-test <binary>  prove the gate can go RED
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
# stay green there. Part (d) needs COMPILER_PROBE (the Makefile passes it).
#
# far-probe.sh puts its sockets under `mktemp -d`, and sun_path holds 108
# bytes: keep TMPDIR short (the Makefile recipe sets TMPDIR=/tmp).
set -u
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/.." && pwd)"
WORLDS="1 2 4 8"
PARK_ROWS="2:1 2:2 2:4 2:8 1:2"   # GOMAXPROCS:world

# Run one world. Output goes to the caller; the status is far-probe.sh's.
# RUN_MAXPROCS, when set, is the GOMAXPROCS of every rank.
run_world() { # binary world [fault rank]
  local bin="$1" world="$2"
  shift 2
  if [ -n "${RUN_MAXPROCS:-}" ]; then
    env GOMAXPROCS="$RUN_MAXPROCS" bash "$HERE/far-probe.sh" "$bin" "$world" "$world" "$@"
  else
    bash "$HERE/far-probe.sh" "$bin" "$world" "$world" "$@"
  fi
}

if [ "${1:-}" = "--self-test" ]; then
  BIN="${2:?usage: far_world_probe.sh --self-test <binary>}"
  SELF="far-world-selftest"
  OUT="$(mktemp)"
  trap 'rm -f "$OUT"' EXIT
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
  if [ -z "${COMPILER_PROBE:-}" ]; then
    echo "$SELF: FAIL (COMPILER_PROBE is not set, so part (d) cannot build the fixture)"
    exit 1
  fi
  W="$(mktemp -d)"
  trap 'rm -f "$OUT"; rm -rf "$W"' EXIT
  CTL_SED='s|^void goo_sched_enter_blocking(void) {|& /* far-world control */|'
  NOH_SED='s|^void goo_sched_enter_blocking(void) {|& return;|; s|^void goo_sched_exit_blocking(void) {|& return;|'
  # park_bin <label> <sed> <count>: builds $W/<label>.bin, 0 on success.
  park_bin() {
    local label="$1" expr="$2" count="$3"
    if ! (cd "$ROOT" && bash scripts/park_mutant.sh src/runtime/concurrency.c "$expr" "$count" "$W/$label.a") > "$W/$label.log" 2>&1; then
      echo "$SELF: FAIL ($label archive not built)"; sed 's/^/        /' "$W/$label.log"; return 1
    fi
    if ! (cd "$ROOT" && GOO_RUNTIME="$W/$label.a" $COMPILER_PROBE -o "$W/$label.bin" examples/far_world_probe.goo) > "$W/$label.cc" 2>&1; then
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
    if RUN_MAXPROCS=2 run_world "$W/nohandoff.bin" 2 > "$OUT" 2>&1; then
      echo "$SELF: FAIL (stayed green with enter and exit as no-ops)"; bad=1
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

BIN="${1:?usage: far_world_probe.sh <binary>}"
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
