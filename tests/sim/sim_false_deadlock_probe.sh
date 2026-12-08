#!/usr/bin/env bash
# Makefile sim-false-deadlock-probe, main path, under Bazel.
#
# Usage: sim_false_deadlock_probe.sh WORKDIR SIM_PROBE.sh PROGRAM SEEDS
#
# scripts/sim_probe.sh builds its program with `make build/sim/<name>`, from
# the repository root. Under Bazel the program is already built (a cc_binary
# linked against the simulator libraries). So this wrapper makes a scratch root
# WORKDIR whose Makefile has ONE rule: build/sim/% copies the prebuilt program.
# sim_probe.sh then runs UNCHANGED: the same 256 seeds, the same replay rule,
# the same trace-header checks, the same verdict line as the Make gate.
#
# The recipe unsets every variable that changes the model, a limit or the wake
# hook, so an ambient value cannot turn a pass into a pass under a weaker model.
# This wrapper unsets the same set.
set -uo pipefail

die() { echo "sim_false_deadlock_probe: $*" >&2; exit 2; }
[ "$#" -eq 4 ] || die "usage: WORKDIR SIM_PROBE.sh PROGRAM SEEDS"
# $PWD prefix, not realpath: runfiles are symlinks, and symlink-escape-lint
# refuses a resolved path.
abs() { case "$1" in /*) printf '%s' "$1" ;; *) printf '%s/%s' "$PWD" "$1" ;; esac; }
WORKDIR="$1"; PROBE="$(abs "$2")"; PROGRAM="$(abs "$3")"; SEEDS="$4"
[ -d "$WORKDIR" ] || die "work directory '$WORKDIR' does not exist"
[ -r "$PROBE" ] || die "sim_probe.sh '$2' is not readable"
[ -x "$PROGRAM" ] || die "program '$3' is not executable"
command -v make >/dev/null || die "make is not on PATH"

cd "$WORKDIR" || die "cannot enter $WORKDIR"
# A tab starts the recipe line, as make needs.
printf 'build/sim/%%:\n\tmkdir -p build/sim && cp "$(SIM_PREBUILT)" $@\n' > Makefile

# The scratch root is not a git repository, so sim_probe.sh takes pwd as ROOT.
exec env -u GOO_SIM_PREEMPT_PPM -u GOO_SIM_STEP_LIMIT -u GOO_SIM_TIME_LIMIT_NS \
    -u GOO_SIM_FAULT_SPURIOUS_WAKE -u GOO_SIM_FAULT_THREAD_CREATE_EAGAIN \
    -u GOO_TEST_WAKE_DELAY_NS -u MAKEFLAGS -u MFLAGS \
    SIM_PREBUILT="$PROGRAM" TMPDIR="$WORKDIR" \
    bash "$PROBE" false_deadlock_test --seeds "$SEEDS"
