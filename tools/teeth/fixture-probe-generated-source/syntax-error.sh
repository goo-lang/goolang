#!/usr/bin/env bash
# Red control of the printf fixture gates (tools/gen_probe_targets.py): one of
# the gate's sources gets a line that does not parse, so every check on that
# source fails, and the gate must go red.
#
#   syntax-error.sh apply|revert <gate>
#
# The source has two copies, and the control edits BOTH the same way, so the
# Make recipe and the Bazel target see the same defect and
# probe-source-drift stays green under the control:
#   Makefile                          the recipe's `printf '...' > build/STEM.goo`
#   tests/probes/src/GATE/STEM.goo    the extracted copy the Bazel target reads
# STEM is the gate's first source in sorted order, so the choice is stable.
#
# FLIP overrides the syntax error for a gate whose check a syntax error also
# satisfies: a reject gate whose only diagnostic check is "error" goes GREEN on
# a parse failure. For it, the control makes the program VALID instead, so the
# compile succeeds and the reject check must fail. family_parity.sh found the
# first (strindex-reject-probe, 2026-12-03).
#
# Once the gate's recipe is deleted (the second commit of a family move), its
# sources move to tests/probes/fixtures/GATE/, the only copy, and only that copy
# is edited. While the recipe exists, a
# printf line that cannot be found is an error, never a skip: a control that
# reaches only one producer would make the two verdicts disagree for a reason
# that is not the gate.
set -euo pipefail
cd "$(dirname "${BASH_SOURCE[0]}")/../../.."
[ "$#" -eq 2 ] || { echo "usage: $0 apply|revert <gate>" >&2; exit 2; }
exec python3 -I - "$1" "$2" <<'PY'
import os, re, sys
action, gate = sys.argv[1], sys.argv[2]
if action not in ("apply", "revert"):
    sys.exit("syntax-error: unknown action %r" % action)
recipe = re.search(r"^%s:" % re.escape(gate), open("Makefile").read(), re.M)
# A gate with a recipe has DERIVED sources under src/; without one, its
# sources are owned under fixtures/.
d = os.path.join("tests/probes", "src" if recipe else "fixtures", gate)
stems = sorted(f[:-4] for f in os.listdir(d) if f.endswith(".goo")) if os.path.isdir(d) else []
if not stems:
    sys.exit("syntax-error: %s has no extracted source under %s" % (gate, d))
stem = stems[0]
# Unique in the tree, so revert removes exactly what apply added.
MARK = "RED_CONTROL_SYNTAX_ERROR here"
# gate -> (text in the source, valid replacement). The text appears once in
# each copy; in the Makefile it is inside the printf format.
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
    if recipe:
        edit("Makefile", frm, to)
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

if not recipe:
    sys.exit(0)  # recipe deleted: the extracted copy is the only one
tail = "' > build/%s.goo" % stem
if action == "apply":
    edit("Makefile", tail, MARK + "\\n" + tail)
else:
    edit("Makefile", MARK + "\\n" + tail, tail)
PY
