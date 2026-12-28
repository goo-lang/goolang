#!/usr/bin/env python3
"""findings_gate.py -- shrink-only gate over one merged SARIF findings file.

The generalisation of docs/misra/tools/gate.py the task text asks for:
that file tallies cppcheck's own (file, rule) pairs from ONE tool's plain
text; this counts the results per (tool, rule, file) from tools/sarif_merge.py's
merged SARIF across every tool at once. The count is compared per
(tool, rule, file) and drops the line, the column and the message, for the
same reason gate.py's own tally() drops line numbers -- see that file's
docstring, and sarif_merge.py's. Each result also carries its stable
"goo/v1" fingerprint, which names a new result in the printed output.

    findings_gate.py check <sarif> <baseline-prefix> <suppressions.tsv>
    findings_gate.py write <sarif> <baseline-prefix> <suppressions.tsv> [<file>...]
    findings_gate.py annotate <sarif> <suppressions.tsv>

annotate (task 18) rewrites <sarif> in place. A result that a suppression row
matches keeps its place in the file and gains
"suppressions": [{"kind": "external", "justification": "D-NN"}], which GitHub
code scanning shows as suppressed. The gate drops such a result from its own
comparison, but the review surface must still list it.

check exits 1 on a regression (a (tool, rule, file) group with more distinct
results now than the baseline holds rows for it).
write records one baseline row for each distinct, non-suppressed result.

FIX ROUND 2 (N1) -- EACH RESULT IS COUNTED. Two results on different lines
can share one fingerprint (the same text twice). A SET of 4-tuples counted
them once, and 545 results were invisible to the gate on the real file. The
tally became a Counter of 4-tuples (rounds 3 and 4 widened the tuple), the baseline keeps one row for each
result (duplicate rows are legal), and the verdict line adds up:
findings = accepted + suppressed + new.

FIX ROUND 3 (OPEN 2) -- DISTINCT RESULTS, NOT RAW RESULTS. A header finding
repeats once for each translation unit that includes it: the same tool, rule,
file, line and fingerprint, 57 times for include/xalloc.h (CFLAGS force-
includes it into 58 units). A new .c file would raise the count and turn the
gate red with no new defect. The unit counted is now the DISTINCT
(tool, rule, file, startLine, fingerprint) result: 3,442 raw results are
3,012 distinct ones. Results on different lines with one fingerprint (the N1
case) stay separate. The baseline keeps the startLine column, so the count
can be computed again from the baseline alone.

FIX ROUND 4 -- THE DISTINCT KEY HAS THE COLUMN AND THE MESSAGE. The
fingerprint is the text of the source LINE, so two different findings of
one rule on one line (two unused parameters in one signature, for example
-Wunused-parameter at src/codegen/nullable_codegen.c:159 for `var_name` and
`pos`) had one round-3 key and counted once. MEASURED (2026-11-08,
build/findings.sarif from gcc 16, clang-tidy 23, Cppcheck 2.22): 14 such
groups in src/, each a real second defect, and one more such result stayed
GREEN. The distinct unit is now
(tool, rule, file, startLine, startColumn, message, fingerprint): 3,442 raw
results are 3,026 distinct ones. A header finding repeated for each
translation unit has the same column and message in every unit, so it still
counts once (zero header groups split). The baseline has 7 columns. Every
field is written with tsv_escape(), so a message with a tab, a newline or a
backslash cannot break a row; an absent startLine or startColumn is an
empty field.

FIX ROUND 1 (I2b) -- THE BASELINE IS KEYED BY TOOLCHAIN SIGNATURE.
<baseline-prefix> is a path prefix, not a file. The gate derives a
toolchain signature from the merged SARIF's own tool.driver versions
(gcc<major>-tidy<major>-cppcheck<major>.<minor>, for example
gcc16-tidy23-cppcheck2.22) and reads <prefix>.<signature>.tsv. MEASURED
(2026-11-08): a toolchain upgrade from LLVM 22 / Cppcheck 2.21 to LLVM 23 /
Cppcheck 2.22 moved clang-tidy by -3 and Cppcheck by +2 baseline rows with
no code change. A baseline for one toolchain is therefore not evidence about
another. When no file matches the current signature the gate FAILS LOUDLY,
names the exact command to make one, and writes a CANDIDATE baseline for
that signature next to the SARIF (under build/) so CI can upload it as an
artifact for a person to commit. It never passes against a missing
baseline, and it never compares against a baseline of a different signature.

SUPPRESSIONS. <suppressions.tsv>: tool<TAB>rule<TAB>file-glob<TAB>justification,
one per line (blank lines and "#" comments skipped). A suppressed
(tool, rule, file) triple is dropped from BOTH sides of the comparison, so
it can never appear as a regression OR an improvement -- it is out of scope,
the same way a cppcheck --suppressions-list entry never reaches
docs/misra/tools/gate.py's own tally at all. Generalises docs/misra/
misra-suppressions.txt's policy across every tool: every justification must
be "D-NN" (a deviation record under docs/misra/deviations/) or
"defect:<tool>:<id>" (a documented checker defect) or the row -- and
therefore the whole gate run -- is red. A suppression with no justification
is not a suppression, it is silence.

FIX ROUND 1 (I1) -- THE COMPARISON KEY IS A COUNT, NOT A SET MEMBERSHIP.
The task's own plan text ("rule, file and fingerprint as the key") and this
module's first cut both compared the RAW SET of (tool, rule, file,
fingerprint) 4-tuples. MEASURED: editing only the TEXT of one already-
accepted finding (its line unchanged, its content edited) changes its
fingerprint, so the OLD 4-tuple vanishes and a NEW one appears for the SAME
(tool, rule, file) -- the set comparison reported this as one improvement
(the old fingerprint) and one regression (the new one) FOR THE SAME
UNDERLYING FINDING, and exited 1. That is nonsense: nothing regressed.

The fix: the gate compares the COUNT of accepted findings per
(tool, rule, file), shrink-only -- a count ABOVE the baseline's is red, EQUAL
or LOWER is green, and a drop is reported as an improvement. Fingerprints
still travel in the SARIF and in every baseline row (one row per distinct
result), but they are used ONLY to NAME which specific results are new in a
regression's printed output -- never as part of the comparison itself.
Editing one finding's text now correctly stays GREEN, because the
(tool, rule, file) count does not move.

MOVED CODE. When a function goes to another file, its findings go with it: one
file falls and the other one rises. moved_results() takes such a result out of
the rise when a baseline row of another file has the same tool, rule, message
and line text, that row is gone now, and the count of that file fell. Each row
and each step of a fall pays for one result, so a copy, or a new finding that
replaces a repaired one, stays RED. The fingerprint holds the file name, so the
gate makes the fingerprint of the old place again from the line text that
tools/sarif_merge.py stores. A row of the suppression list names a file, so a
suppressed finding that moves out of it is new.

After a move, `write SARIF BASELINE SUPPRESSIONS FILE...` takes the rows of the
named files from the run and leaves the other rows. A complete update would also
lower every other count, and an open branch can be red after that.
"""
import collections
import fnmatch
import json
import os
import re
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from sarif_merge import LINE_TEXT_PROPERTY, fingerprint  # noqa: E402

REPO_ROOT = os.path.dirname(HERE)
JUSTIFICATION_RE = re.compile(r"^(D-\d+|defect:[^:\s]+:.+)$")
DEVIATIONS_DIR = os.path.join(REPO_ROOT, "docs", "misra", "deviations")
UPDATE_COMMAND = "scripts/findings_probe.sh --update-baseline"


def _major(version):
    m = re.match(r"\s*(\d+)", version or "")
    return m.group(1) if m else None


def _major_minor(version):
    m = re.match(r"\s*(\d+)\.(\d+)", version or "")
    return "%s.%s" % m.groups() if m else None


def toolchain_signature(sarif_path):
    """gcc<major>-tidy<major>-cppcheck<major>.<minor>, read from the merged
    SARIF's own driver versions -- never from the machine, so the signature
    names the toolchain that PRODUCED the findings. A tool absent from the
    file, or with an unparseable version, contributes '<tool>unknown', which
    matches no committed baseline and therefore fails loudly."""
    with open(sarif_path, encoding="utf-8") as f:
        doc = json.load(f)
    gcc = tidy = cppcheck = None
    for run in doc.get("runs", []):
        driver = run.get("tool", {}).get("driver", {})
        name = driver.get("name")
        version = driver.get("semanticVersion") or driver.get("version")
        if name == "GNU C23":
            gcc = _major(version)
        elif name == "clang-tidy":
            tidy = _major(version)
        elif name == "Cppcheck":
            cppcheck = _major_minor(version)
    return "gcc%s-tidy%s-cppcheck%s" % (gcc or "unknown", tidy or "unknown", cppcheck or "unknown")


def baseline_file(prefix, signature):
    return "%s.%s.tsv" % (prefix, signature)


# A baseline field must hold no TAB (the column separator) and no LF or CR
# (Python's universal-newline reader ends a row at either). Backslash is the
# escape character, so it is escaped too. Four escapes, nothing else: the
# text stays readable in a diff, and every other character is written as it
# is.
_TSV_ESCAPES = {"\\": "\\\\", "\t": "\\t", "\n": "\\n", "\r": "\\r"}
_TSV_UNESCAPES = {v[1]: k for k, v in _TSV_ESCAPES.items()}
_TSV_ESCAPE_RE = re.compile(r"\\(.?)", re.DOTALL)


def tsv_escape(field):
    return "".join(_TSV_ESCAPES.get(c, c) for c in field)


def tsv_unescape(field):
    """The inverse of tsv_escape, in ONE pass, so the text \\n (backslash,
    n) and an escaped newline cannot be confused. Raises ValueError on an
    escape that tsv_escape never writes, or on a lone trailing backslash."""
    def one(m):
        if m.group(1) not in _TSV_UNESCAPES:
            raise ValueError("unknown escape %r" % m.group(0))
        return _TSV_UNESCAPES[m.group(1)]
    return _TSV_ESCAPE_RE.sub(one, field)


def tally(sarif_path):
    """Returns (keys, per_tool, texts) where keys is a Counter of
    (tool, rule, file, startLine, startColumn, message, fingerprint)
    7-tuples, one count for each DISTINCT result (FIX ROUND 2 / N1: not one
    for each distinct fingerprint; FIX ROUND 3: the same tuple from another
    translation unit is one result; FIX ROUND 4: another column or message
    on the same line is another result). Every element is a str, and an
    absent startLine or startColumn is "". It gives the per-(tool,rule,file)
    COUNTS and the fingerprints that name new results in check()'s output.
    per_tool is a {tool_name: raw_result_count} Counter, for the verdict
    line. texts gives the line text of each key, for moved_results().

    FIX ROUND 1 (M6): a tool's entry is registered on EVERY run, even one
    with zero results (`per_tool[tool] += 0` still creates the Counter key)
    -- before this fix, a run with no results (findings-probe-subgates on an
    all-green pipeline, for example) was silently absent from per_tool
    entirely, so the verdict line named four tools when five actually ran."""
    with open(sarif_path, encoding="utf-8") as f:
        doc = json.load(f)
    keys = collections.Counter()
    per_tool = collections.Counter()
    texts = {}
    for run in doc.get("runs", []):
        tool = run.get("tool", {}).get("driver", {}).get("name", "unknown")
        per_tool[tool] += 0
        for result in run.get("results", []):
            rule = result.get("ruleId", "")
            locations = result.get("locations") or []
            physical = locations[0].get("physicalLocation", {}) if locations else {}
            file_ = physical.get("artifactLocation", {}).get("uri", "")
            region = physical.get("region", {})
            line = str(region.get("startLine", ""))
            column = str(region.get("startColumn", ""))
            message = result.get("message", {}).get("text", "")
            fp = result.get("fingerprints", {}).get("goo/v1", "")
            key = (tool, rule, file_, line, column, message, fp)
            keys[key] = 1
            texts[key] = result.get("properties", {}).get(LINE_TEXT_PROPERTY, "")
            per_tool[tool] += 1
    return keys, per_tool, texts


def group_by_triple(keys):
    """Counter of tally()'s 7-tuples -> {(tool, rule, file): Counter of
    fingerprints}. It drops the line, the column and the message, so a line
    shift or a reworded message moves no count. The sum of a triple's Counter
    is its COUNT -- the comparison unit."""
    grouped = collections.defaultdict(collections.Counter)
    for (tool, rule, file_, _line, _column, _message, fp), n in keys.items():
        grouped[(tool, rule, file_)][fp] += n
    return grouped


def moved_results(now_keys, base_keys, texts):
    """{(tool, rule, file): Counter of fingerprints}: the results that came to each
    file from another one. See MOVED CODE in the module docstring. A result without a
    line text is never one of them: nothing shows that it is the same code. When a
    result fits two old files, the first one pays. That choice can refuse a move, and it
    never accepts more results than the old files lost."""
    now_groups, base_groups = group_by_triple(now_keys), group_by_triple(base_keys)

    def rise(triple):
        return (sum(now_groups.get(triple, {}).values())
                - sum(base_groups.get(triple, {}).values()))

    def rows(keys):
        # A result without its line and column, which a move changes.
        return collections.Counter(
            (tool, rule, file_, message, fp)
            for (tool, rule, file_, _line, _column, message, fp) in keys.elements())

    gone = rows(base_keys) - rows(now_keys)
    fall = {triple: -rise(triple) for triple in sorted(base_groups) if rise(triple) < 0}
    moved = collections.defaultdict(collections.Counter)
    for key in sorted(now_keys):
        tool, rule, file_, _line, _column, message, fp = key
        triple, text = (tool, rule, file_), texts.get(key, "")
        came = now_groups[triple][fp] - base_groups.get(triple, {}).get(fp, 0)
        if not text or moved[triple][fp] >= came:
            continue
        if sum(moved[triple].values()) >= rise(triple):
            continue
        for (old_tool, old_rule, old_file), left in fall.items():
            old_row = (tool, rule, old_file, message, fingerprint(rule, old_file, text))
            if (old_tool, old_rule) == (tool, rule) and left > 0 and gone[old_row] > 0:
                gone[old_row] -= 1
                fall[(tool, rule, old_file)] -= 1
                moved[triple][fp] += 1
                break
    return moved


def load_suppressions(path, deviations_dir=None):
    """Returns (rows, bad) where rows is a list of
    (tool, rule, file_glob, justification) and bad is a list of
    (line_no, raw_line, reason) for every row this gate must refuse.

    FIX ROUND 1 (I3): a "D-NN" justification must name a record that EXISTS
    as <deviations_dir>/D-NN.md. The shape alone let D-99 through."""
    if deviations_dir is None:
        deviations_dir = DEVIATIONS_DIR
    rows, bad = [], []
    if not os.path.isfile(path):
        return rows, bad
    with open(path, encoding="utf-8") as f:
        for lineno, raw in enumerate(f, start=1):
            line = raw.rstrip("\n")
            if not line.strip() or line.lstrip().startswith("#"):
                continue
            parts = line.split("\t")
            if len(parts) != 4:
                bad.append((lineno, line, "expected 4 tab-separated columns (tool, rule, file-glob, justification)"))
                continue
            tool, rule, file_glob, justification = parts
            if not JUSTIFICATION_RE.match(justification):
                bad.append((lineno, line, "justification %r is neither D-NN nor defect:<tool>:<id>" % justification))
                continue
            if justification.startswith("D-") and \
                    not os.path.isfile(os.path.join(deviations_dir, justification + ".md")):
                bad.append((lineno, line, "deviation record %s.md does not exist under %s"
                            % (justification, deviations_dir)))
                continue
            rows.append((tool, rule, file_glob, justification))
    return rows, bad


def is_suppressed(tool, rule, file_, suppressions):
    for s_tool, s_rule, s_glob, _just in suppressions:
        if s_tool != "*" and s_tool != tool:
            continue
        if not fnmatch.fnmatch(rule, s_rule):
            continue
        if not fnmatch.fnmatch(file_, s_glob):
            continue
        return True
    return False


def filter_suppressed(keys, suppressions):
    return collections.Counter(
        {k: n for k, n in keys.items() if not is_suppressed(k[0], k[1], k[2], suppressions)})


def matching_justification(tool, rule, file_, suppressions):
    """The justification of the FIRST row that matches, or None."""
    for s_tool, s_rule, s_glob, just in suppressions:
        if is_suppressed(tool, rule, file_, [(s_tool, s_rule, s_glob, just)]):
            return just
    return None


def annotate_doc(doc, suppressions):
    """Adds the SARIF suppressions entry to each matching result and returns
    how many it marked. A result is never removed. An entry that is already
    there is replaced, so a second run gives the same file."""
    marked = 0
    for run in doc.get("runs", []):
        tool = run.get("tool", {}).get("driver", {}).get("name", "unknown")
        for result in run.get("results", []):
            locations = result.get("locations") or []
            physical = locations[0].get("physicalLocation", {}) if locations else {}
            file_ = physical.get("artifactLocation", {}).get("uri", "")
            just = matching_justification(tool, result.get("ruleId", ""), file_, suppressions)
            if just is None:
                result.pop("suppressions", None)
                continue
            result["suppressions"] = [{"kind": "external", "justification": just}]
            marked += 1
    return marked


BASELINE_COLUMNS = ("tool", "rule", "file", "startLine", "startColumn", "message", "fingerprint")


def read_baseline(path):
    """Counter of tally()'s 7-tuples, decoded with tsv_unescape. A row with
    another column count, or with an escape tsv_escape never writes, exits
    loudly: a baseline the gate cannot read is not a baseline."""
    keys = collections.Counter()
    if not os.path.isfile(path):
        return keys
    with open(path, encoding="utf-8") as f:
        for lineno, line in enumerate(f, start=1):
            line = line.rstrip("\n")
            if not line.strip() or line.startswith("#"):
                continue
            parts = line.split("\t")
            if len(parts) != len(BASELINE_COLUMNS):
                sys.exit("findings-gate: FAIL -- %s:%d has a row with %d columns, expected %d "
                         "(%s); regenerate it with `%s`"
                         % (path, lineno, len(parts), len(BASELINE_COLUMNS),
                            ", ".join(BASELINE_COLUMNS), UPDATE_COMMAND))
            try:
                keys[tuple(tsv_unescape(p) for p in parts)] = 1
            except ValueError as e:
                sys.exit("findings-gate: FAIL -- %s:%d: %s; regenerate it with `%s`"
                         % (path, lineno, e, UPDATE_COMMAND))
    return keys


def write_baseline(path, keys, sarif_path):
    # M5: a baseline must not record the machine. sarif_path arrives as an
    # ABSOLUTE path from every real caller (scripts/findings_probe.sh always
    # passes $REPO_ROOT/build/findings.sarif), and that absolute path used
    # to be written verbatim into this committed file's header comment --
    # leaking one worktree's own filesystem layout into version control.
    # Recorded relative to REPO_ROOT instead, the same way every other path
    # in this file already is.
    display_path = os.path.relpath(sarif_path, REPO_ROOT) if os.path.isabs(sarif_path) else sarif_path
    with open(path, "w", encoding="utf-8") as f:
        f.write(
            "# findings-probe SHRINK-ONLY baseline. Regenerate with:\n"
            "#   scripts/findings_probe.sh --update-baseline\n"
            "# One line per DISTINCT result:\n"
            "#   tool<TAB>rule<TAB>file<TAB>startLine<TAB>startColumn<TAB>message<TAB>fingerprint\n"
            "# (the same tuple from another translation unit is one result). An absent\n"
            "# startLine or startColumn is an empty field. In every field a backslash,\n"
            "# TAB, LF and CR are written as \\\\, \\t, \\n and \\r. The fingerprint is\n"
            "# tools/sarif_merge.py's own stable \"goo/v1\" hash -- rule id + repo-relative\n"
            "# file + the finding's own normalised line text, NOT its line number.\n"
            "# The GATE compares COUNTS per (tool, rule, file) -- see this module's own\n"
            "# docstring, FIX ROUND 1 / I1. The fingerprint column exists to NAME which\n"
            "# specific lines are new when a count rises; it is not itself the key.\n"
            "# A (tool, rule, file) whose count here is above a later run's is an\n"
            "# IMPROVEMENT. A count above what is recorded here is a REGRESSION and fails\n"
            "# the gate. Suppressed rows (docs/misra/findings-suppressions.tsv) never\n"
            "# appear here at all. Never edit by hand.\n"
            "# %d accepted findings, from %s.\n" % (sum(keys.values()), display_path)
        )
        for k in sorted(keys):
            for _ in range(keys[k]):
                f.write("\t".join(tsv_escape(field) for field in k) + "\n")


def with_rows_of(files, now_keys, base_keys):
    """The baseline after an update of `files` only: their rows come from the
    run, and each other row stays. Also returns the files for which neither
    side has a row, because a wrong name must not look like an update."""
    named = set(files)
    keys = collections.Counter({k: c for k, c in base_keys.items() if k[2] not in named})
    keys.update({k: c for k, c in now_keys.items() if k[2] in named})
    known = {k[2] for k in base_keys} | {k[2] for k in now_keys}
    return keys, sorted(named - known)


def check(sarif_path, baseline_prefix, suppressions_path, deviations_dir=None):
    """Returns (rc, lines) -- lines is the full report, ready to print.

    FIX ROUND 1 (I1) and ROUND 2 (N1): compares the COUNT of distinct
    results per (tool, rule, file), not raw set membership -- see this module's
    own docstring for the measured reason. A regression's printed line still
    names the SPECIFIC new fingerprints (now-minus-baseline, within that
    triple), for a human to find the actual new line; that naming is
    cosmetic and never affects the red/green decision."""
    rows, bad = load_suppressions(suppressions_path, deviations_dir)
    out = []
    if bad:
        out.append("findings-gate: FAIL -- %d suppression row(s) in %s have no valid justification:"
                    % (len(bad), suppressions_path))
        for lineno, line, reason in bad:
            out.append("    line %d: %s (%s)" % (lineno, line, reason))
        return 1, out

    now_keys, per_tool, texts = tally(sarif_path)
    signature = toolchain_signature(sarif_path)
    baseline_path = baseline_file(baseline_prefix, signature)
    if not os.path.isfile(baseline_path):
        candidate = os.path.join(os.path.dirname(os.path.abspath(sarif_path)),
                                 os.path.basename(baseline_path))
        write_baseline(candidate, filter_suppressed(now_keys, rows), sarif_path)
        out.append("findings-gate: FAIL -- no baseline for toolchain signature %s (%s is absent)."
                    % (signature, baseline_path))
        out.append("    A baseline for another toolchain is not evidence about this one.")
        out.append("    A candidate baseline was written to %s." % candidate)
        out.append("    To accept it: run `%s` on this toolchain and commit the file, or copy the candidate to %s."
                    % (UPDATE_COMMAND, baseline_path))
        return 1, out
    base_keys = read_baseline(baseline_path)
    now_f = filter_suppressed(now_keys, rows)
    base_f = filter_suppressed(base_keys, rows)

    now_triples = group_by_triple(now_f)
    base_triples = group_by_triple(base_f)

    moved = moved_results(now_f, base_f, texts)
    moved_total = sum(sum(fps.values()) for fps in moved.values())
    regressions, improvements = [], []
    new_total = 0
    for triple in sorted(set(now_triples) | set(base_triples)):
        now_fps = now_triples.get(triple, collections.Counter())
        base_fps = base_triples.get(triple, collections.Counter())
        moved_fps = moved.get(triple, collections.Counter())
        now_c, base_c = sum(now_fps.values()), sum(base_fps.values())
        new_c = now_c - base_c - sum(moved_fps.values())
        if new_c > 0:
            new_total += new_c
            regressions.append((triple, base_c, now_c,
                                sorted((now_fps - base_fps - moved_fps).elements())))
        elif now_c < base_c:
            improvements.append((triple, base_c, now_c, sorted((base_fps - now_fps).elements())))

    if improvements:
        out.append("findings-gate: %d (tool, rule, file) group(s) shrank since the baseline. "
                    "Tighten it with --update-baseline." % len(improvements))
        for (tool, rule, file_), base_c, now_c, fps in improvements[:10]:
            out.append("    %-16s %-40s %-40s %d -> %d" % (tool, rule, file_, base_c, now_c))

    if moved_total:
        out.append("findings-gate: %d result(s) moved to another file with their code. Take the new "
                   "rows of these files, so that the next change is compared with the new place: "
                   "tools/findings_gate.py write SARIF BASELINE SUPPRESSIONS OLD_FILE NEW_FILE..."
                   % moved_total)

    per_tool_str = ", ".join("%s: %d" % (n, c) for n, c in sorted(per_tool.items()))
    # distinct = accepted + suppressed + moved + new. Every term counts DISTINCT
    # results (round 3); the raw total is printed beside it so the dedupe shows.
    raw = sum(per_tool.values())
    distinct = sum(now_keys.values())
    suppressed = distinct - sum(now_f.values())
    accepted = distinct - suppressed - moved_total - new_total
    verdict = ("%s: %d findings (%s), %d distinct = %d accepted + %d suppressed + %d moved + %d new, "
               "toolchain %s, baseline %s (%d rows)"
               % (sarif_path, raw, per_tool_str, distinct, accepted, suppressed, moved_total, new_total,
                  signature, baseline_path, sum(base_keys.values())))

    if regressions:
        out.append("findings-gate: FAIL -- %d (tool, rule, file) group(s) rose above the baseline"
                    % len(regressions))
        for (tool, rule, file_), base_c, now_c, fps in regressions[:20]:
            new_str = ", ".join(fp[:12] for fp in fps[:3])
            out.append("    %-16s %-40s %-40s %d -> %d  new: %s"
                        % (tool, rule, file_, base_c, now_c, new_str))
        out.append("findings-gate: FAIL %s" % verdict)
        return 1, out

    out.append("findings-gate: PASS %s" % verdict)
    return 0, out


def main(argv):
    if argv == ["--self-test"]:
        return self_test()
    if len(argv) == 3 and argv[0] == "annotate":
        rows, bad = load_suppressions(argv[2])
        if bad:
            print("findings-gate: FAIL -- %d suppression row(s) in %s have no valid justification:"
                  % (len(bad), argv[2]))
            for lineno, line, reason in bad:
                print("    line %d: %s (%s)" % (lineno, line, reason))
            return 1
        with open(argv[1], encoding="utf-8") as f:
            doc = json.load(f)
        marked = annotate_doc(doc, rows)
        with open(argv[1], "w", encoding="utf-8") as f:
            json.dump(doc, f, indent=1, sort_keys=True)
            f.write("\n")
        print("findings-gate: annotate marked %d result(s) of %s as suppressed (%d suppression row(s))"
              % (marked, argv[1], len(rows)))
        return 0
    if len(argv) < 4 or argv[0] not in ("check", "write") or (argv[0] == "check" and len(argv) != 4):
        sys.exit(__doc__)
    mode, sarif_path, baseline_prefix, suppressions_path = argv[:4]

    if mode == "write":
        rows, bad = load_suppressions(suppressions_path)
        if bad:
            print("findings-gate: FAIL -- %d suppression row(s) in %s have no valid justification:"
                  % (len(bad), suppressions_path))
            for lineno, line, reason in bad:
                print("    line %d: %s (%s)" % (lineno, line, reason))
            return 1
        keys, _, _ = tally(sarif_path)
        keys = filter_suppressed(keys, rows)
        baseline_path = baseline_file(baseline_prefix, toolchain_signature(sarif_path))
        files = argv[4:]
        if files:
            base = read_baseline(baseline_path)
            if not base:
                print("findings-gate: FAIL -- %s has no rows, so there is nothing to keep. Write all rows first."
                      % baseline_path)
                return 1
            keys, unknown = with_rows_of(files, keys, base)
            if unknown:
                print("findings-gate: FAIL -- neither the run nor %s has a finding in: %s"
                      % (baseline_path, ", ".join(unknown)))
                return 1
        write_baseline(baseline_path, keys, sarif_path)
        print("findings-gate: wrote %s -- %d accepted findings (%s from %s)"
              % (baseline_path, sum(keys.values()), "%d file(s)" % len(files) if files else "all", sarif_path))
        return 0

    rc, lines = check(sarif_path, baseline_prefix, suppressions_path)
    print("\n".join(lines))
    return rc


# --self-test: the module's own logic in isolation, one case for each
# finding of the review rounds. scripts/findings_probe.sh's own --self-test
# drives the same module through the shell entry point.
def self_test():
    ok = True
    sig = "gcc16-tidy23-cppcheck2.22"
    with tempfile.TemporaryDirectory() as tmp:
        def drivers(extra_tool_results=()):
            # The three drivers the signature reads; GNU C23 carries the results.
            return [
                {"tool": {"driver": {"name": "GNU C23", "version": "16.2.1 20261029"}},
                 "results": list(extra_tool_results)},
                {"tool": {"driver": {"name": "clang-tidy", "version": "23.1.4"}}, "results": []},
                {"tool": {"driver": {"name": "Cppcheck", "semanticVersion": "2.22.0"}}, "results": []},
            ]

        def write_sarif(path, results):
            with open(path, "w", encoding="utf-8") as f:
                json.dump({"version": "2.1.0", "runs": drivers(results)}, f)

        def result(rule, file_, fp, line=1, col=1, msg="x"):
            return {"ruleId": rule, "message": {"text": msg},
                    "locations": [{"physicalLocation": {"artifactLocation": {"uri": file_},
                                                        "region": {"startLine": line, "startColumn": col}}}],
                    "fingerprints": {"goo/v1": fp}}

        prefix = os.path.join(tmp, "baseline")
        write_baseline(baseline_file(prefix, sig),
                       collections.Counter({("GNU C23", "r1", "a.c", "1", "1", "x", "fp1"): 1}), "seed")
        devs = os.path.join(tmp, "deviations")
        os.mkdir(devs)
        open(os.path.join(devs, "D-01.md"), "w", encoding="utf-8").close()

        def run_check(sarif, suppressions):
            return check(sarif, prefix, suppressions, devs)

        # (a) a result NOT in the baseline -> RED.
        sarif_a = os.path.join(tmp, "a.sarif")
        write_sarif(sarif_a, [result("r1", "a.c", "fp1"), result("r2", "b.c", "fp2")])
        suppressions_empty = os.path.join(tmp, "empty-suppressions.tsv")
        open(suppressions_empty, "w", encoding="utf-8").close()
        rc, _ = run_check(sarif_a, suppressions_empty)
        if rc == 1:
            print("    ok: a finding not in the baseline is RED")
        else:
            print("FAIL: a new finding did not go RED (rc=%d)" % rc)
            ok = False

        # I1 REGRESSION CASE: editing the TEXT of one already-accepted
        # finding (same count, new fingerprint) must stay GREEN.
        sarif_edited = os.path.join(tmp, "edited.sarif")
        write_sarif(sarif_edited, [result("r1", "a.c", "fp1x")])
        rc, lines = run_check(sarif_edited, suppressions_empty)
        if rc == 0:
            print("    ok: editing one accepted finding's text (same count, new fingerprint) stays GREEN")
        else:
            print("FAIL: editing an accepted finding's text alone went RED: %r" % lines)
            ok = False

        # N1: three results that share one fingerprint (the same text on three
        # lines) against a baseline of ONE row must be RED. A set of keys
        # counted them as one finding and passed.
        sarif_dup = os.path.join(tmp, "dup.sarif")
        write_sarif(sarif_dup, [result("r1", "a.c", "fp1", 1), result("r1", "a.c", "fp1", 2),
                                result("r1", "a.c", "fp1", 3)])
        rc, lines = run_check(sarif_dup, suppressions_empty)
        if rc == 1 and "1 -> 3" in "\n".join(lines) and "1 accepted + 0 suppressed + 0 moved + 2 new" in lines[-1]:
            print("    ok: three results with one fingerprint against a baseline of one are RED")
        else:
            print("FAIL: duplicate-fingerprint results were not counted (rc=%d): %r" % (rc, lines))
            ok = False

        # OPEN 2 (round 3): a header finding repeats once for each translation
        # unit that includes it -- the same tuple on the SAME line. One more
        # copy must stay GREEN, or a new .c file turns the gate red with no
        # new defect.
        sarif_unit = os.path.join(tmp, "unit.sarif")
        write_sarif(sarif_unit, [result("r1", "a.c", "fp1", 1)] * 2)
        rc, lines = run_check(sarif_unit, suppressions_empty)
        if rc == 0:
            print("    ok: one more copy of a result on the same line (another translation unit) stays GREEN")
        else:
            print("FAIL: a same-line duplicate went RED (rc=%d): %r" % (rc, lines))
            ok = False

        # ROUND 4: two DIFFERENT findings of one rule on one line (two unused
        # parameters in one signature) share tool, rule, file, line and
        # fingerprint -- the fingerprint is the line's text. Their column and
        # message differ. Against a baseline that holds one of them, the
        # second one is new and must be RED.
        sarif_sameline = os.path.join(tmp, "sameline.sarif")
        write_sarif(sarif_sameline, [result("r1", "a.c", "fp1", 1, 1, "x"),
                                     result("r1", "a.c", "fp1", 1, 9, "unused parameter 'pos'")])
        rc, lines = run_check(sarif_sameline, suppressions_empty)
        if rc == 1 and "1 -> 2" in "\n".join(lines) and "1 accepted + 0 suppressed + 0 moved + 1 new" in lines[-1]:
            print("    ok: a second finding on the same line, with another column and message, is RED")
        else:
            print("FAIL: a second finding on the same line was merged into the first (rc=%d): %r" % (rc, lines))
            ok = False

        # ROUND 4: the message column survives a round trip through the TSV.
        # A tab, LF, CR or backslash in a message must not split a row, and the
        # TEXT backslash-n must stay distinct from a newline. A row with no
        # startLine and no startColumn (the pthread-return-probe shape) parses.
        awkward = ("GNU C23", "r1", "a.c", "", "", "tab\there\nLF\rCR \\ and \\n text", "fp1")
        plain = ("GNU C23", "r1", "a.c", "7", "3", "tab\\there", "fp1")
        trip = os.path.join(tmp, "trip.tsv")
        write_baseline(trip, collections.Counter({awkward: 1, plain: 1}), "seed")
        try:
            back = read_baseline(trip)
        except SystemExit as e:
            back = "read_baseline exited: %s" % e.code
        with open(trip, encoding="utf-8") as f:
            data_rows = [l for l in f if not l.startswith("#")]
        if back == collections.Counter({awkward: 1, plain: 1}) and len(data_rows) == 2:
            print("    ok: a message with a tab, a newline and a backslash, and empty line/column fields, round-trip")
        else:
            print("FAIL: the TSV round trip changed the rows: %r -> %r" % ([awkward, plain], back))
            ok = False

        # Round 3, now a case: a baseline row with the wrong column count, or
        # with an escape that tsv_escape never writes, fails loudly.
        for name, row, needle in (("short", "GNU C23\tr1\ta.c\t1\tfp1\n", "with 5 columns, expected 7"),
                                  ("escape", "GNU C23\tr1\ta.c\t1\t1\tbad \\q\tfp1\n", "unknown escape")):
            bad = os.path.join(tmp, "bad-%s.tsv" % name)
            with open(bad, "w", encoding="utf-8") as f:
                f.write(row)
            try:
                read_baseline(bad)
                message = None
            except SystemExit as e:
                message = str(e.code)
            if message and needle in message:
                print("    ok: a baseline row (%s) the gate cannot read fails loudly" % name)
            else:
                print("FAIL: a bad baseline row (%s) did not fail loudly: %r" % (name, message))
                ok = False

        # M6: the verdict line must name EVERY tool that ran, including one
        # whose run produced zero results.
        rc, lines = run_check(sarif_edited, suppressions_empty)
        if "clang-tidy: 0" in lines[-1] and "toolchain %s" % sig in lines[-1]:
            print("    ok: the verdict line names a zero-result tool and the toolchain signature")
        else:
            print("FAIL: the verdict line misses a zero-result tool or the signature: %r" % lines[-1])
            ok = False

        # I2b: a toolchain with no baseline file is RED, names the update
        # command, and leaves a candidate baseline beside the SARIF. A
        # baseline for ANOTHER signature must not be used.
        sarif_other = os.path.join(tmp, "other.sarif")
        with open(sarif_other, "w", encoding="utf-8") as f:
            runs = drivers([result("r1", "a.c", "fp1")])
            runs[1]["tool"]["driver"]["version"] = "24.0.0"
            json.dump({"version": "2.1.0", "runs": runs}, f)
        rc, lines = run_check(sarif_other, suppressions_empty)
        candidate = os.path.join(tmp, "baseline.gcc16-tidy24-cppcheck2.22.tsv")
        if rc == 1 and any(UPDATE_COMMAND in l for l in lines) and os.path.isfile(candidate):
            print("    ok: a toolchain with no baseline is RED, names the command, and writes a candidate")
        else:
            print("FAIL: a missing-signature baseline did not fail loudly (rc=%d, candidate=%s): %r"
                  % (rc, os.path.isfile(candidate), lines))
            ok = False

        # (b) a suppression row with an empty justification -> RED.
        bad_suppressions = os.path.join(tmp, "bad-suppressions.tsv")
        with open(bad_suppressions, "w", encoding="utf-8") as f:
            f.write("GNU C23\tr2\tb.c\t\n")
        rc, lines = run_check(sarif_a, bad_suppressions)
        if rc == 1 and any("no valid justification" in l for l in lines):
            print("    ok: a suppression row with an empty justification is RED")
        else:
            print("FAIL: an empty-justification suppression row did not go RED: %r" % lines)
            ok = False

        # I3: a well-shaped justification naming a record that does not
        # exist (D-99) is RED.
        missing_record = os.path.join(tmp, "missing-record.tsv")
        with open(missing_record, "w", encoding="utf-8") as f:
            f.write("GNU C23\tr2\tb.c\tD-99\n")
        rc, lines = run_check(sarif_a, missing_record)
        if rc == 1 and any("D-99.md does not exist" in l for l in lines):
            print("    ok: a suppression naming a nonexistent deviation record (D-99) is RED")
        else:
            print("FAIL: a suppression naming D-99 did not go RED: %r" % lines)
            ok = False

        # (c) a merged file that fails schema validation -> RED. M4: this
        # drives tools/sarif_merge.py --validate-only for real. A copy of
        # sarif_a without its required "version" field must exit nonzero.
        invalid = os.path.join(tmp, "invalid.sarif")
        with open(sarif_a, encoding="utf-8") as f:
            doc = json.load(f)
        del doc["version"]
        with open(invalid, "w", encoding="utf-8") as f:
            json.dump(doc, f)
        proc = subprocess.run([sys.executable, os.path.join(REPO_ROOT, "tools", "sarif_merge.py"),
                               "--validate-only", invalid], capture_output=True, text=True)
        if proc.returncode != 0 and "SCHEMA INVALID" in proc.stdout + proc.stderr:
            print("    ok: a schema-invalid merged file makes sarif_merge.py --validate-only exit nonzero")
        else:
            print("FAIL: a schema-invalid file did not fail validation (rc=%d): %s%s"
                  % (proc.returncode, proc.stdout, proc.stderr))
            ok = False

        # MOVED CODE. A finding that leaves one file and appears in another one, with
        # the same rule, message and line text, is not new.
        def moved_result(rule, file_, text, line=1, msg="x"):
            r = result(rule, file_, fingerprint(rule, file_, text), line, 1, msg)
            r["properties"] = {LINE_TEXT_PROPERTY: text}
            return r

        def row(rule, file_, text, line=1, msg="x"):
            return ("GNU C23", rule, file_, str(line), "1", msg, fingerprint(rule, file_, text))

        move_prefix = os.path.join(tmp, "moves")
        write_baseline(baseline_file(move_prefix, sig), collections.Counter({
            row("r1", "old.c", "int a;", 1): 1, row("r1", "old.c", "int b;", 2): 1,
            row("r1", "old.c", "int b;", 3): 1, row("r1", "other.c", "int c;", 1): 1,
            row("r1", "twin.c", "int b;", 1): 1,
            row("r3", "old.c", ""): 1}), "seed")
        whole_file = moved_result("r3", "old.c", "")
        twin = moved_result("r1", "twin.c", "int b;", 1)
        stay = [moved_result("r1", "other.c", "int c;", 1), whole_file, twin]
        old_a = moved_result("r1", "old.c", "int a;", 1)
        old_b = [moved_result("r1", "old.c", "int b;", n) for n in (2, 3)]
        move_cases = [
            # (name, results, rc, moved, new)
            ("nothing moved", stay + [old_a] + old_b, 0, 0, 0),
            ("one finding moved to a new file", stay + old_b + [moved_result("r1", "new.c", "int a;", 9)], 0, 1, 0),
            ("two equal lines moved to two files",
             stay + [old_a, moved_result("r1", "new.c", "int b;", 1), moved_result("r1", "new2.c", "int b;", 1)], 0, 2, 0),
            ("one more copy of an equal line in the same file",
             stay + old_b + [old_a, moved_result("r1", "other.c", "int c;", 2)], 1, 0, 1),
            ("one finding moved to a file that has an equal line",
             stay + old_b[:1] + [old_a, moved_result("r1", "twin.c", "int b;", 5)], 0, 1, 0),
            ("a copy: the old place still has it",
             stay + [old_a] + old_b + [moved_result("r1", "new.c", "int a;", 9)], 1, 0, 1),
            ("one line moved and is in two new places",
             stay + old_b + [moved_result("r1", "new.c", "int a;", 1), moved_result("r1", "new2.c", "int a;", 1)], 1, 1, 1),
            ("a new finding, and another one was repaired",
             stay + old_b + [moved_result("r1", "new.c", "int z;", 9)], 1, 0, 1),
            ("the same text with another rule",
             stay + old_b + [moved_result("r2", "new.c", "int a;", 9)], 1, 0, 1),
            ("the same text with another message",
             stay + old_b + [moved_result("r1", "new.c", "int a;", 9, "y")], 1, 0, 1),
            ("one finding moved, and the old file has a new one",
             stay + old_b + [moved_result("r1", "old.c", "int n;", 7), moved_result("r1", "new.c", "int a;", 9)], 1, 0, 1),
            ("one finding moved, and the new file has a new one",
             stay + old_b + [moved_result("r1", "new.c", "int a;", 9), moved_result("r1", "new.c", "int n;", 7)], 1, 1, 1),
            ("a finding with no line text is in another file",
             [r for r in stay if r is not whole_file] + [old_a] + old_b + [moved_result("r3", "new.c", "")], 1, 0, 1),
        ]
        for name, results, want_rc, want_moved, want_new in move_cases:
            sarif_move = os.path.join(tmp, "move.sarif")
            write_sarif(sarif_move, results)
            rc, lines = check(sarif_move, move_prefix, suppressions_empty, devs)
            want = "%d moved + %d new" % (want_moved, want_new)
            if rc == want_rc and want in lines[-1]:
                print("    ok: %s is %s (%s)" % (name, "RED" if want_rc else "GREEN", want))
            else:
                print("FAIL: %s: rc=%d, want %d and %r: %r" % (name, rc, want_rc, want, lines))
                ok = False

        # An update of selected files: after a move, the rows of the two files
        # come from the run. In the other files the slack stays, and a new
        # finding does not go in.
        only_prefix = os.path.join(tmp, "only")
        only_base = baseline_file(only_prefix, sig)
        moved_run = stay[:1] + [moved_result("r1", "new.c", "int a;", 9), moved_result("r1", "other.c", "int n;", 3)]
        for name, before, files, want_rc, want_files in [
                ("the rows of two files", stay + [old_a] + old_b, ["old.c", "new.c"], 0,
                 {"new.c": 1, "other.c": 1, "twin.c": 1}),
                ("a file without a finding", stay + [old_a] + old_b, ["no.c"], 1, None),
                ("no baseline of this toolchain", None, ["new.c"], 1, None)]:
            sarif_only = os.path.join(tmp, "only.sarif")
            if before is None:
                os.remove(only_base)
            else:
                write_sarif(sarif_only, before)
                write_baseline(only_base, tally(sarif_only)[0], sarif_only)
            old_rows = read_baseline(only_base)
            write_sarif(sarif_only, moved_run)
            rc = main(["write", sarif_only, only_prefix, suppressions_empty] + files)
            rows_now = read_baseline(only_base)
            got = dict(collections.Counter(k[2] for k in rows_now))
            if rc == want_rc and (got == want_files if want_files else rows_now == old_rows):
                print("    ok: an update of selected files: %s" % name)
            else:
                print("FAIL: an update of selected files: %s: rc=%d, rows %r" % (name, rc, got))
                ok = False

        # (d) the SAME sarif, now WITH a suppression naming a record that
        # exists (D-01) -> only r1 is compared, already in the baseline -> GREEN.
        real_suppressions = os.path.join(tmp, "real-suppressions.tsv")
        with open(real_suppressions, "w", encoding="utf-8") as f:
            f.write("GNU C23\tr2\tb.c\tD-01\n")
        rc, lines = run_check(sarif_a, real_suppressions)
        if rc == 0:
            print("    ok: suppressing the new finding's (tool, rule, file) with an existing record is GREEN")
        else:
            print("FAIL: a validly-suppressed new finding still went RED: %r" % lines)
            ok = False

    # Task 18: a suppressed result keeps its place and gains the SARIF
    # suppressions entry. The first case is the negative control: a result
    # that no row matches carries no entry (and a stale entry is cleared).
    doc = {"runs": [{"tool": {"driver": {"name": "GNU C23"}}, "results": [
        {"ruleId": "r2", "locations": [{"physicalLocation": {"artifactLocation": {"uri": "b.c"}}}]},
        {"ruleId": "r1", "suppressions": [{"kind": "external", "justification": "D-77"}],
         "locations": [{"physicalLocation": {"artifactLocation": {"uri": "a.c"}}}]}]}]}
    marked = annotate_doc(doc, [("GNU C23", "r2", "b.c", "D-01")])
    res = doc["runs"][0]["results"]
    if (marked == 1 and len(res) == 2
            and res[0]["suppressions"] == [{"kind": "external", "justification": "D-01"}]
            and "suppressions" not in res[1]):
        print("    ok: a suppressed result keeps its place and gains kind external with its D-NN; an unmatched one has none")
    else:
        print("FAIL: annotate_doc gave %r (marked %d)" % (res, marked))
        ok = False

    if ok:
        print("findings_gate.py --self-test: PASS")
        return 0
    print("findings_gate.py --self-test: FAIL")
    return 1


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
