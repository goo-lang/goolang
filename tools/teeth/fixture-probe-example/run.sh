#!/usr/bin/env bash
# Red control of the 6 run and abort gates of family 'fixture probe (example)':
# one edit of the gate's source that keeps it compiling but breaks the very
# thing the gate asserts (the stdout, the exit status, or the panic). A syntax
# error would only prove the compile check, which every gate has, so each
# control breaks the gate's own assertion. The source is the only copy
# (examples/): the Make recipe and the Bazel target see the same defect, and
# the control applies after the recipe is deleted.
#
#   run.sh apply|revert <gate>
#
# apply replaces OLD with NEW, exactly once. A second apply finds no OLD and
# is refused. revert replaces NEW with OLD, exactly once.
set -euo pipefail
cd "$(dirname "${BASH_SOURCE[0]}")/../../.."
[ "$#" -eq 2 ] || { echo "usage: $0 apply|revert <gate>" >&2; exit 2; }
exec python3 -I - "$1" "$2" <<'PY'
import sys
action, gate = sys.argv[1], sys.argv[2]
if action not in ("apply", "revert"):
    sys.exit("run.sh: unknown action %r" % action)
# gate -> (source, OLD, NEW). An unlisted gate is an error, never a skip.
EDITS = {
    # stdout "comptime block ok" -> a different line
    "comptime-block-probe": ("examples/comptime_block_probe.goo",
        'fmt.Println("comptime block ok")', 'fmt.Println("comptime block RED")'),
    # exit 55 (fib(10)) -> exit 34 (fib(9))
    "comptime-probe": ("examples/comptime_probe.goo",
        "comptime const FIB10 int = fib(10)", "comptime const FIB10 int = fib(9)"),
    # the nil call no longer happens: exit 0, not 2
    "funcnil-abort-probe": ("examples/funcnil_abort.goo",
        "\tf(1)\n", "\t_ = f\n"),
    # the last check panics: exit 2, not 0
    "funcval-nilcmp-probe": ("examples/funcval_nilcmp.goo",
        "if f(21) != 42 {", "if f(21) != 43 {"),
    # the assertion succeeds: exit 0, not 2
    "iface-assert-dynname-probe": ("examples/iface_assert_dynname_probe.goo",
        "var x interface{} = true", 'var x interface{} = "s"'),
    # the assertion to an empty interface succeeds: exit 0, not 2
    "iface-target-assert-abort-probe": ("examples/iface_target_assert_abort_probe.goo",
        "_ = x.(Speaker)", "_ = x.(interface{})"),
}
if gate not in EDITS:
    sys.exit("run.sh: %s is not a run gate of this family" % gate)
path, old, new = EDITS[gate]
if action == "revert":
    old, new = new, old
text = open(path).read()
n = text.count(old)
if n != 1:
    sys.exit("run.sh: %s holds %d matches of %r, expected 1 (%s)" % (
        path, n, old, "already applied?" if action == "apply" else "not applied?"))
open(path, "w").write(text.replace(old, new))
PY
