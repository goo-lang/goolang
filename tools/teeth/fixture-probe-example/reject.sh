#!/usr/bin/env bash
# Red control of the 19 reject gates of family 'fixture probe (example)': the
# gate's own source gets a line that does not parse. The compile then fails
# with a syntax error instead of the diagnostic the gate wants, so the check on
# that diagnostic fails. The source is the only copy (examples/), so the Make
# recipe and the Bazel target see the same defect, and the control still
# applies after the recipe is deleted.
#
#   reject.sh apply|revert <gate>
#
# A syntax error cannot satisfy a gate that wants one specific text. One gate
# does want the text "syntax error": multivar-reject-probe (its program is
# rejected by the PARSER). A parse failure from the control would satisfy it, so
# FLIP makes that program VALID instead (the same device as
# tools/teeth/fixture-probe-generated-source/syntax-error.sh): the compile
# succeeds and the reject check "compiled cleanly" must fail.
set -euo pipefail
cd "$(dirname "${BASH_SOURCE[0]}")/../../.."
[ "$#" -eq 2 ] || { echo "usage: $0 apply|revert <gate>" >&2; exit 2; }
exec python3 -I - "$1" "$2" <<'PY'
import os, sys
action, gate = sys.argv[1], sys.argv[2]
if action not in ("apply", "revert"):
    sys.exit("reject.sh: unknown action %r" % action)
# gate -> source stem in examples/. An unlisted gate is an error, never a skip.
STEMS = {
    "baremod-reject-probe": "baremod_reject",
    "cascade-binop-reject-probe": "cascade_binop_reject",
    "cascade-reject-probe": "cascade_reject",
    "multivar-reject-probe": "multivar_reject",
    "variadic-range-reject-probe": "variadic_range_reject",
    "variadic-reject-probe": "variadic_reject",
    "constconv-reject-probe": "constconv_reject",
    "constelem-reject-probe": "constelem_reject",
    "constexact-reject-probe": "constexact_reject",
    "constf32-reject-probe": "constf32_reject",
    "constf64-reject-probe": "constf64_reject",
    "constint8-reject-probe": "constint8_reject",
    "constmod-reject-probe": "constmod_reject",
    "constnul-reject-probe": "constnul_reject",
    "consttrunc-reject-probe": "consttrunc_reject",
    "constuint8-reject-probe": "constuint8_reject",
    "floatmod-reject-probe": "floatmod_reject",
    "loopcapture-reject-probe": "loopcapture_reject",
    "nonconst-arraylen-reject-probe": "nonconst_arraylen_reject",
}
# gate -> (text in the source, valid replacement). Appears once in the source.
FLIP = {
    "multivar-reject-probe": ("var a, b int = 1", "var a, b int"),
}
if gate not in STEMS:
    sys.exit("reject.sh: %s is not a reject gate of this family" % gate)
src = os.path.join("examples", STEMS[gate] + ".goo")
text = open(src).read()
if gate in FLIP:
    old, new = FLIP[gate] if action == "apply" else FLIP[gate][::-1]
    if text.count(old) != 1:
        sys.exit("reject.sh: %s holds %d matches of %r, expected 1 (%s)" % (
            src, text.count(old), old, "already applied?" if action == "apply" else "not applied?"))
    open(src, "w").write(text.replace(old, new))
    sys.exit(0)
if not text.endswith("\n"):
    sys.exit("reject.sh: %s does not end in a newline" % src)
# Unique in the tree, so revert removes exactly what apply added.
MARK = "RED_CONTROL_SYNTAX_ERROR here\n"
if action == "apply":
    # A second apply would add a second marker that revert cannot remove.
    if MARK in text:
        sys.exit("reject.sh: %s already holds the control; revert it first" % src)
    open(src, "w").write(text + MARK)
else:
    if text.count(MARK) != 1:
        sys.exit("reject.sh: %s holds %d markers, expected 1" % (src, text.count(MARK)))
    open(src, "w").write(text.replace(MARK, ""))
PY
