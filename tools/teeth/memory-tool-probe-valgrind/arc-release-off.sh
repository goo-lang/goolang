#!/usr/bin/env bash
# Red control of the six arc_* valgrind gates: the "release ON" build is made
# with release OFF, so nothing is reclaimed and the gate must go red.
#
#   arc-release-off.sh apply|revert <gate>
#
# The gate has two producers that name its build mode in two places, and the
# control flips BOTH, so the Make recipe and the Bazel target see the defect:
#   scripts/<gate>.sh    the `get_fixture_bin KEY ... on` line (Make compiles)
#   tests/probes/BUILD or a .bzl file beside it   the `"KEY": (..., "on", ...)` entry (Bazel builds)
# `revert` flips the same two spots back. It edits nothing else.
set -euo pipefail
cd "$(dirname "${BASH_SOURCE[0]}")/../../.."
[ "$#" -eq 2 ] || { echo "usage: $0 apply|revert <gate>" >&2; exit 2; }
exec python3 -I - "$1" "$2" <<'PY'
import glob, re, sys
action, gate = sys.argv[1], sys.argv[2]
# gate -> (script, build key)
TABLE = {
    "arc-concat-operand-probe": ("scripts/arc_concat_operand_probe.sh", "co_on"),
    "arc-map-key-local-probe": ("scripts/arc_map_key_local_probe.sh", "mk_on"),
    "arc-multi-assign-probe": ("scripts/arc_multi_assign_probe.sh", "ma_on"),
    "arc-reassign-probe": ("scripts/arc_reassign_probe.sh", "ra_on"),
    "arc-loop-carried-probe": ("scripts/arc_loop_carried_probe.sh", "arc_lc_on"),
    "arc-release-probe": ("scripts/arc_release_probe.sh", "arc_on"),
}
if action not in ("apply", "revert") or gate not in TABLE:
    sys.exit("arc-release-off: unknown action or gate: %s %s" % (action, gate))
script, key = TABLE[gate]
frm, to = ("on", "off") if action == "apply" else ("off", "on")

def edit(paths, pattern, repl):
    changed = {}
    total = 0
    for path in paths:
        new, n = re.subn(pattern, repl, open(path).read(), flags=re.M)
        total += n
        if n:
            changed[path] = new
    if total != 1:
        sys.exit("arc-release-off: %s: %d matches of %r, expected 1" % (" ".join(paths), total, pattern))
    for path, new in changed.items():
        open(path, "w").write(new)

edit([script], r"^(get_fixture_bin %s \S+ \S+ )%s\b" % (re.escape(key), frm), r"\g<1>%s" % to)
edit(["tests/probes/BUILD"] + sorted(glob.glob("tests/probes/*.bzl")), r'("%s": \([^\n]*?, )"%s"' % (re.escape(key), frm), r'\g<1>"%s"' % to)
PY
