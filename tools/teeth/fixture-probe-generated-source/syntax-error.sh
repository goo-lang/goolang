#!/usr/bin/env bash
# Red control of the printf fixture gates (tools/gen_probe_targets.py): one of
# the gate's sources gets a line that does not parse, so every check on that
# source fails, and the gate must go red.
#
#   syntax-error.sh apply|revert <gate>
#
# The control edits the gate's first source in tests/probes/fixtures/GATE/, the
# only copy. (Until Task 9 the gate's printf recipe held a second copy, and the
# control edited both.) STEM is the gate's first source in sorted order, so the
# choice is stable.
#
# FLIP overrides the syntax error for a gate whose check a syntax error also
# satisfies: a reject gate whose only diagnostic check is "error" goes GREEN on
# a parse failure. For it, the control makes the program VALID instead, so the
# compile succeeds and the reject check must fail. family_parity.sh found the
# first (strindex-reject-probe, 2026-12-03).
#
set -euo pipefail
cd "$(dirname "${BASH_SOURCE[0]}")/../../.."
[ "$#" -eq 2 ] || { echo "usage: $0 apply|revert <gate>" >&2; exit 2; }
exec python3 -I - "$1" "$2" <<'PY'
import os, sys
action, gate = sys.argv[1], sys.argv[2]
if action not in ("apply", "revert"):
    sys.exit("syntax-error: unknown action %r" % action)
d = os.path.join("tests/probes/fixtures", gate)
stems = sorted(f[:-4] for f in os.listdir(d) if f.endswith(".goo")) if os.path.isdir(d) else []
if not stems:
    sys.exit("syntax-error: %s has no source under %s" % (gate, d))
stem = stems[0]
# Unique in the tree, so revert removes exactly what apply added.
MARK = "RED_CONTROL_SYNTAX_ERROR here"
# gate -> (text in the source, valid replacement). The text appears once.
FLIP = {
    "strindex-reject-probe": ("s[1] = 90;", "_ = s[1];"),
}

def edit(path, old, new):
    s = open(path).read()
    if s.count(old) != 1:
        sys.exit("syntax-error: %s: %d matches of %r, expected 1" % (path, s.count(old), old))
    open(path, "w").write(s.replace(old, new))

src = os.path.join(d, stem + ".goo")
if gate in FLIP:
    frm, to = FLIP[gate] if action == "apply" else FLIP[gate][::-1]
    edit(src, frm, to)
    sys.exit(0)

text = open(src).read()
if not text.endswith("\n"):
    sys.exit("syntax-error: %s does not end in a newline" % src)
if action == "apply":
    # A second apply would add a second marker that revert cannot remove.
    if MARK in text:
        sys.exit("syntax-error: %s already holds the control; revert it first" % src)
    edit(src, text, text + MARK + "\n")
else:
    edit(src, MARK + "\n", "")

PY
