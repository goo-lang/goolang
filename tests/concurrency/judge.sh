#!/usr/bin/env bash
# Run one concurrency test program under a time bound and judge its result.
# The Make recipes of the four stress gates and the two script probes did this
# with `timeout N`, an exit-status test, and (for two of them) output greps.
#
# Usage: judge.sh --timeout N --rc R [--env NAME=VALUE]... [--min-wake-delay-ns F]
#                 [--stdout-empty] [--stdout-grep RE] [--stderr-grep TEXT] -- BIN [ARG]...
#
#   --timeout N           the bound of the recipe, in seconds. 124 is a HANG.
#   --rc R                the exit status that the gate expects (0, or 2 for a
#                         planned deadlock abort).
#   --env NAME=VALUE      set one variable for the run. Every other variable is
#                         inherited, except GOO_TEST_WAKE_DELAY_NS, which is
#                         unset unless this flag sets it (the recipe's
#                         `env -u` for the run with no delay).
#   --min-wake-delay-ns F refuse a GOO_TEST_WAKE_DELAY_NS below F (the floor
#                         of scripts/false_deadlock_probe.sh: a window narrower
#                         than 20 polls proves nothing).
#   --stdout-empty        stdout must be empty.
#   --stdout-grep RE      stdout must hold a line that matches RE (grep -q).
#   --stderr-grep TEXT    stderr must hold TEXT (grep -qF).
#
# Exit: 0 pass, 1 fail, 2 misuse or a tool failure.
set -uo pipefail

TIMEOUT=""; WANT_RC=""; FLOOR=""; STDOUT_EMPTY=0; STDOUT_GREP=""; STDERR_GREP=""
ENVS=()

die() { echo "judge: $*" >&2; exit 2; }

while [ $# -gt 0 ]; do
    case "$1" in
        --timeout) TIMEOUT="${2:-}"; shift 2 ;;
        --rc) WANT_RC="${2:-}"; shift 2 ;;
        --env) ENVS+=("${2:-}"); shift 2 ;;
        --min-wake-delay-ns) FLOOR="${2:-}"; shift 2 ;;
        --stdout-empty) STDOUT_EMPTY=1; shift ;;
        --stdout-grep) STDOUT_GREP="${2:-}"; shift 2 ;;
        --stderr-grep) STDERR_GREP="${2:-}"; shift 2 ;;
        --) shift; break ;;
        *) die "unknown argument '$1'" ;;
    esac
done
[ "$#" -ge 1 ] || die "a program after --"
BIN="$1"; shift
case "$TIMEOUT" in ''|*[!0-9]*) die "--timeout needs a number of seconds, not '$TIMEOUT'" ;; esac
case "$WANT_RC" in ''|*[!0-9]*) die "--rc needs a number, not '$WANT_RC'" ;; esac
[ -x "$BIN" ] || die "program '$BIN' is not executable"

DELAY=""
for e in "${ENVS[@]}"; do
    case "$e" in *=*) ;; *) die "--env needs NAME=VALUE, not '$e'" ;; esac
    [ "${e%%=*}" = "GOO_TEST_WAKE_DELAY_NS" ] && DELAY="${e#*=}"
done
if [ -n "$FLOOR" ]; then
    case "$DELAY" in ''|*[!0-9]*) die "GOO_TEST_WAKE_DELAY_NS=\"$DELAY\" is not a nanosecond count" ;; esac
    [ "$DELAY" -ge "$FLOOR" ] || die "wake delay ${DELAY}ns is below the ${FLOOR}ns floor"
fi

W="$(mktemp -d "${TEST_TMPDIR:-/tmp}/judge.XXXXXX")" || die "mktemp failed"
trap 'rm -rf -- "$W"' EXIT

# `env -u` first, so an ambient hook value cannot change the run. The variables
# of --env come after it.
timeout -k 5 "$TIMEOUT" env -u GOO_TEST_WAKE_DELAY_NS "${ENVS[@]}" "$BIN" "$@" >"$W/out" 2>"$W/err"
rc=$?
if [ "$rc" -eq 124 ] || [ "$rc" -eq 137 ]; then
    echo "judge: FAIL $BIN: HANG, no result in ${TIMEOUT}s (exit $rc)"
    exit 1
fi
if [ "$rc" -ne "$WANT_RC" ]; then
    echo "judge: FAIL $BIN: exit $rc, expected $WANT_RC"
    sed 's/^/  stderr: /' "$W/err" | head -20
    exit 1
fi
if [ "$STDOUT_EMPTY" -eq 1 ] && [ -s "$W/out" ]; then
    echo "judge: FAIL $BIN: stdout is not empty"
    sed 's/^/  stdout: /' "$W/out" | head -20
    exit 1
fi
if [ -n "$STDOUT_GREP" ] && ! grep -q -- "$STDOUT_GREP" "$W/out"; then
    echo "judge: FAIL $BIN: exit $rc without the stdout line '$STDOUT_GREP'"
    sed 's/^/  stdout: /' "$W/out" | head -20
    exit 1
fi
if [ -n "$STDERR_GREP" ] && ! grep -qF -- "$STDERR_GREP" "$W/err"; then
    echo "judge: FAIL $BIN: exit $rc without the stderr text '$STDERR_GREP'"
    sed 's/^/  stderr: /' "$W/err" | head -20
    exit 1
fi
# The program's own result line (for example fanin-stress's batch count) is
# the evidence the Make recipe printed, so a pass keeps it in the test log.
sed 's/^/  stdout: /' "$W/out" | head -20
echo "judge: PASS $BIN${*:+ $*} (exit $rc, bound ${TIMEOUT}s)"
exit 0
