#!/usr/bin/env bash
# overflow_check_probe.sh - --check=overflow and //goo:wraps
# (testing/fault design of 2026-12-25, sections 2, 3 and 7).
#
# Usage: scripts/overflow_check_probe.sh limits | off | forms | wraps | replay | seams
#        scripts/overflow_check_probe.sh survey
#        scripts/overflow_check_probe.sh record
#        scripts/overflow_check_probe.sh --self-test
#
# limits   each integer type with + - * += -= *= ++ --: the value at the limit
#          passes, one step after it ends with exit code 16 and one exact line.
#          The expected values are exact Python integers.
# off      the same programs without the option give the stored output of Go.
# forms    the check holds for each form of an operand and of a function.
# wraps    //goo:wraps turns the check off for one function, and only that one.
# replay   the replay line has the option, and the pasted line agrees.
# seams    named types, package initialisers, imported packages, os.Exit(16),
#          buffered output, and 20 seeds with values of fault.Int, two times each:
#          the program, the report and the trace must give the same values.
# survey   a tool, not a gate: each program in examples/ with the option.
# record   writes tests/overflow_check/go_*.out again. It needs `go`, so no
#          gate runs it.
#
# The modes share no file, so they can run at the same time.
# Exit: 0 every part holds; 1 a part does not; 2 the check could not run.
# Environment: COMPILER (default bin/goo), GOO_RUNTIME_SIM, as in the sim probes.
#
# TEETH: scripts/overflow_check.py
set -uo pipefail
ulimit -c 0 2>/dev/null

if [ -n "${TEST_SRCDIR:-}" ]; then
	ROOT="$TEST_SRCDIR/${TEST_WORKSPACE:-_main}"
else
	ROOT="$(cd "$(dirname "$0")/.." && pwd)" || exit 2
fi
command -v python3 >/dev/null || { echo "overflow-check-probe: TOOL FAILURE: no python3" >&2; exit 2; }
exec python3 -I "$ROOT/scripts/overflow_check.py" "$ROOT" "$@"
