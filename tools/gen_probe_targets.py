#!/usr/bin/env python3
"""Emit Bazel probe targets from the Makefile's probe recipes.

WHY GENERATED. There are 186 probe gates. Hand-writing 63 target declarations
produces a diff nobody can review, and a hand edit that drifts from its recipe
is invisible. Generating them makes the BUILD file a derivation, and
tests/probes/targets_current.sh gates that it is current.

WHY IT REFUSES TO GUESS. The parse below is an INFERENCE about what a recipe
asserts, and a systematically wrong inference produces confidently green tests
rather than an error. So every recipe that does not match the narrow shape this
understands is OMITTED and printed to stderr with a reason. Silent omission
would be the worst outcome: a gate that looks migrated and is not.

Four probes were already known to need this before it was written:

  asi-gocompat-probe   22 printf cases, not one fixture
  arc-release-probe    24 fixtures in one recipe
  readline-probe       pipes stdin, and uses a .probe_expected.txt sidecar
  osargs-probe         passes argv to the built binary

THE PRINTF CATEGORY works from tests/probes/src/, not from examples/. Those
gates build their sources inside their own recipes, so the sources were
extracted (tools/probe_source_drift.sh) and one gate can own several. Each
SOURCE becomes its own target, and each is refused independently.

The refusal bar is higher there, because a printf recipe asserts per source and
this parse must not emit a target that asserts LESS than the recipe does. A
weaker target is green, and green is what you expect to see. So any assertion
shape not modelled here -- a captured-stdout comparison, a diff, a line count,
a regex alternation -- refuses the source outright.

Usage: gen_probe_targets.py <census-file> > tests/probes/generated.bzl
"""
import os
import re
import subprocess
import sys

MAKEFILE = "Makefile"
SRC_DIR = "tests/probes/src"

# Fixtures that cannot pass until phase 3c brings NNG in.
NNG_FIXTURES = {
    "far_shim_probe", "lanes_allreduce_probe", "lanes_jacobi_probe",
    "lanes_monomorphize_probe", "lanes_partition_probe",
    "lanes_repartition_probe", "lanes_stencil_probe",
    "lanes_stencilstep_probe", "lanes_stencilstep_r2_probe",
}


def recipe(gate):
    out = subprocess.run(
        ["awk", "-v", "p=^%s:" % gate,
         "$0~p{f=1;next} f&&/^[^\\t]/{exit} f", MAKEFILE],
        capture_output=True, text=True)
    return out.stdout


def parse(gate, body):
    """Return (target_dict, None) or (None, reason-for-omission)."""
    if "printf" in body:
        return None, "generates source or input with printf"
    # stdin INTO THE BUILT BINARY only. `wc -l < build/x.actual.txt` is a
    # shell redirect in an assertion, not input to the program under test.
    if re.search(r"\./build/\S+\s*<", body):
        return None, "pipes stdin into the built binary"

    srcs = sorted(set(re.findall(r"examples/([a-z0-9_]+)\.goo", body)))
    if not srcs:
        return None, "compiles no examples/*.goo"
    if len(srcs) > 1:
        return None, "references %d fixtures, not one" % len(srcs)
    src = srcs[0]

    if re.search(r"rc -eq 0|-x build/", body):
        # A compile-reject probe. Extract the diagnostic it demands: the
        # grep -q that is NOT the LLVM-verifier guard.
        msgs = []
        for ll in logical_lines(body):
            for g in _greps(ll):
                if _is_guard(g.msg):
                    # The verifier guard FAILS when its text is there, so it
                    # must be in the absent form; any other form is unread.
                    if g.polarity != "absent":
                        return None, ("verifier guard is not in the ABSENT form "
                                      "this generator reads exactly (R139)")
                    continue
                if g.polarity != "present":
                    return None, ("diagnostic grep is not in a PRESENT form "
                                  "this generator reads exactly (R139)")
                msgs.append(g.msg)
        msgs = [m for m in msgs if "|" not in m]  # a regex alternation is not a fixed string
        if len(msgs) != 1:
            return None, "reject probe with %d extractable diagnostics" % len(msgs)
        return {"gate": gate, "name": gate.replace("-", "_"), "src": src,
                "reject": True, "stderr": msgs[0], "nng": False}, None

    exps = sorted(set(re.findall(r"examples/([a-z0-9_.]+\.txt)", body)))
    exps = [e for e in exps if e.endswith("expected.txt")]
    if len(exps) != 1:
        return None, "found %d expected files, need exactly one" % len(exps)
    exp = exps[0]
    if exp != src + ".expected.txt".replace(".goo", ""):
        # accept the standard <src>.expected.txt only
        if exp != "%s.expected.txt" % src:
            return None, "non-standard expected sidecar '%s'" % exp

    # argv passed to the built binary would change what runs. A redirect
    # (`> out.txt`) is not an argument -- the first version of this rule read
    # one as an argument and omitted 48 of 80 probes.
    if re.search(r"\./build/\S+\s+(?![<>|&])\S", body):
        return None, "passes arguments to the built binary"

    return {"gate": gate, "name": gate.replace("-", "_"), "src": src,
            "expected": exp, "reject": False,
            "nng": src in NNG_FIXTURES}, None


def logical_lines(body):
    """Join backslash continuations. A recipe's assertions for one source sit
    on the SAME logical line as its run, and on different physical ones."""
    out, cur = [], ""
    for ln in body.split("\n"):
        cur += ln.rstrip("\\")
        if ln.rstrip().endswith("\\"):
            continue
        out.append(cur)
        cur = ""
    if cur:
        out.append(cur)
    return out


# Assertion shapes this generator does NOT model. Their presence in a source's
# lines refuses that source: emitting anyway would assert less than the recipe.
UNMODELLED = [
    (r'"\$\$out"', "compares captured stdout"),
    (r"\$\$\(\./build/", "captures stdout in a substitution"),
    (r"\bdiff\b", "diffs output against a file"),
    (r"\bwc -l\b", "counts output lines"),
]

# The LLVM-verifier guard is boilerplate in every reject recipe and contains an
# alternation. goo_reject_probe implements that assertion natively, so it must
# be stripped BEFORE the alternation check below -- reading it as an
# unmodelled shape refused 44 sources for having standard boilerplate.
LLVM_GUARD = re.compile(r'grep -q[iEF]* +"[^"]*Module verification[^"]*"')


def _alternation_outside_the_llvm_guard(blob):
    return re.search(r'grep -q[iEF]* +"[^"]*\|', LLVM_GUARD.sub("", blob))


GREP_Q = re.compile(r'grep -q([iEF]*) +"([^"]+)"')


def _is_guard(msg):
    return "Module verification" in msg or "LLVM ERROR" in msg


class _Grep:
    """One `grep -q` on a recipe line, with the polarity the line gives it and
    the file it reads (None when the shape is not read)."""

    def __init__(self, flags, msg, polarity, path=None):
        self.flags, self.msg, self.polarity, self.path = flags, msg, polarity, path


# The FAIL branch of a read grep must end the recipe: `exit 1` inside the
# `then ... fi` or the `{ ... }`. A `then :; fi` or a branch that only echoes
# asserts nothing, so reading it as an assertion would make a target stricter
# than the recipe in one place and hide that the recipe checks nothing.
_THEN_FAIL = re.compile(r"\s+(\S+)\s*;\s*then\b(.*?)\bfi\b")
_OR_FAIL = re.compile(r"\s+(\S+)\s*\|\|\s*\{(.*?)\}")


def _greps(line):
    """Every `grep -q "..."` of a logical line, each with its POLARITY (R139).

    present  `if ! grep -q "X" FILE; then FAIL`  or  `grep -q "X" FILE || {FAIL}`
             -- the recipe FAILS when X is missing, so X must be PRESENT.
    absent   `if grep -q "X" FILE; then FAIL`
             -- the recipe FAILS when X is there, so X must be ABSENT.
    unread   any other shape (`&&`, a `!` in a position not listed, a pipe),
             a FAIL branch with no `exit 1`, and EVERY `grep` on the line that
             GREP_Q does not match (`grep -qv`, `grep -q -v`, `grep -qw`,
             `grep -c`, a single-quoted pattern). Without that last rule a
             second assertion on the line would be dropped, and the target
             would be weaker than the recipe.

    A stderr_contains target asserts PRESENCE. Reading an `absent` grep as a
    diagnostic would turn "must not print X" into "must print X", a green test
    for the opposite of what the recipe checks. So the caller refuses a
    non-guard grep that is not `present`, and a guard that is not `absent`.
    """
    out = []
    matches = list(GREP_Q.finditer(line))
    for m in matches:
        before, after = line[:m.start()], line[m.end():]
        then = _THEN_FAIL.match(after)
        orf = _OR_FAIL.match(after)
        pol, path = "unread", None
        if then and re.search(r"\bexit 1\b", then.group(2)):
            if re.search(r"\bif\s+!\s*$", before):
                pol, path = "present", then.group(1)
            elif re.search(r"\bif\s*$", before):
                pol, path = "absent", then.group(1)
        elif (orf and re.search(r"\bexit 1\b", orf.group(2))
              and re.fullmatch(r"\s*@?\s*", before)):
            pol, path = "present", orf.group(1)
        out.append(_Grep(m.group(1), m.group(2), pol, path))
    for _ in range(len(re.findall(r"\bgrep\b", line)) - len(matches)):
        out.append(_Grep("", "", "unread"))
    return out


# An escaped bracket in a BRE (`grep -q`, no -E and no -F) stands for the
# bracket itself, so `\[\]string` is the fixed text `[]string`.
_ESCAPED_BRACKET = re.compile(r"\\([\[\]])")


def _fixed_text(flags, msg):
    """The fixed string that `grep -q<flags> "msg"` matches, or None if the
    pattern is a regex. None keeps the caller's refusal. Defined after
    REGEX_META below, which it reads."""
    if "E" in flags or "F" in flags:
        return None if REGEX_META.search(msg) else msg
    rest = _ESCAPED_BRACKET.sub("", msg)
    if rest == msg:
        return None if REGEX_META.search(msg) else msg
    # G4. Escaped brackets are the ONLY metacharacter allowed here. A dot is a
    # wildcard in a BRE. The plain path above (no escaped bracket) still reads
    # a dot as a fixed character, which is STRICTER than the recipe (it matches
    # only a dot) and so drops no check; this new path refuses it, so that no
    # new target depends on that difference.
    if REGEX_META.search(rest) or "." in rest:
        return None
    return _ESCAPED_BRACKET.sub(lambda m: m.group(1), msg)


def _diagnostics(lines, stem):
    """Fixed diagnostic strings grepped out of this stem's stderr.

    Returns (messages, saw_case_insensitive, regexes, unread). stderr_contains
    is a case-SENSITIVE fixed match, so a recipe's `grep -qiE "error"` cannot
    be expressed here: the real output says "Error". Asserting the
    case-sensitive form instead is a different assertion, so the caller refuses
    the source. `regexes` holds the messages that are not fixed strings, kept
    in `messages` so the callers' counts stay as they were. `unread` counts the
    greps whose polarity is not read exactly (R139).
    """
    msgs, nocase, regexes, unread = [], False, set(), 0
    for l in lines:
        if not re.search(r"build/%s\.err" % re.escape(stem), l):
            continue
        for g in _greps(l):
            # A read grep must read THIS source's stderr; a grep of another
            # file on the same line is an assertion this target cannot hold.
            if g.polarity != "unread" and g.path != "build/%s.err" % stem:
                unread += 1
                continue
            if _is_guard(g.msg):
                if g.polarity != "absent":
                    unread += 1
                continue
            if g.polarity != "present":
                unread += 1
                continue
            fixed = _fixed_text(g.flags, g.msg)
            if fixed is None:
                regexes.add(g.msg)
                fixed = g.msg
            msgs.append(fixed)
            if "i" in g.flags:
                nocase = True
    return sorted(set(msgs)), nocase, regexes, unread


# stderr_contains is a FIXED-STRING match (grep -qF in tools/run_probe.sh). A
# recipe's `grep -qE "cannot use \[\]int"` is a REGEX, and copying its pattern
# in verbatim asserts something the recipe never asserted. It also breaks
# Starlark, which rejects \[ as an escape -- the loud half of the same problem.
REGEX_META = re.compile(r"[\\\[\](){}*+?|^$]")


def _accept_line_re(stem):
    """The ONE compile line an accept target may stand for, matched in full.

    An accept test (run_fixture_test.sh --accept) holds: the compile exits 0, a
    binary is written, and stderr has no LLVM verifier noise. So the line may
    carry the verifier guard and nothing else. Any other check on the line --
    a `syntax error` grep, an -o path the gate is about -- is an assertion the
    target would drop, and a weaker target is a green one.
    """
    s = re.escape(stem)
    fail = r'then echo "[^"]*"; cat build/%s\.err; exit 1; fi' % s
    return re.compile(
        r'@"\$\(COMPILER\)" build/%s\.goo -o build/%s\.out 2>build/%s\.err; '
        r'rc=\$\$\?; if \[ \$\$rc -ne 0 \]; %s'
        r'(; if grep -qiE "Module verification failed\|LLVM ERROR" build/%s\.err; %s)?;?'
        % (s, s, s, fail, s, fail))


def _norm(line):
    return re.sub(r"\s+", " ", line).strip()


def _negated_accept_re(stem):
    s = re.escape(stem)
    return re.compile(
        r'@if ! "?\$\(COMPILER\)"? -o build/%s build/%s\.goo 2>build/%s\.err; '
        r'then echo "[^"]*"; cat build/%s\.err; exit 1; fi' % (s, s, s, s))


def _reject_line_re(stem):
    """G2: the compile line of a reject source whose diagnostic is on its own
    line. `if COMPILER ...; then FAIL; fi` fails the recipe when the compile
    SUCCEEDS."""
    s = re.escape(stem)
    return re.compile(
        r'@if "?\$\(COMPILER\)"? -o build/%s build/%s\.goo 2>build/%s\.err; '
        r'then echo "[^"]*"; exit 1; fi' % (s, s, s))


def _diag_line_re(stem):
    """G2: the diagnostic line. `grep -q "X" build/S.err || { FAIL; }` fails
    the recipe when X is missing, so X must be PRESENT."""
    s = re.escape(stem)
    return re.compile(
        r'@grep -q(i?) +"([^"]+)" build/%s\.err \|\| '
        r'\{ echo "[^"]*"; cat build/%s\.err; exit 1; \}' % (s, s))


def _writes_source(line, stem):
    return re.search(r"> *build/%s\.goo" % re.escape(stem), line) is not None


def _unread_lines(lls, stem, read):
    """Lines that name the source, that no rule above read, and that are not
    the line that writes it or a comment. A rule that builds a target from
    SOME of the lines must not leave an assertion on another."""
    return [l for l in lls
            if re.search(r"build/%s\b" % re.escape(stem), l)
            and not any(l is r for r in read)
            and not _writes_source(l, stem)
            and not l.strip().startswith("@#")]


def _separate_line_reject(gate, lls, stem, comps, name):
    """G2. Return (target, None), (None, reason), or None when the recipe does
    not have this shape at all (the caller then keeps its own refusal)."""
    diag_re = _diag_line_re(stem)
    diags = [l for l in lls if diag_re.fullmatch(_norm(l))]
    if not diags:
        return None
    if len(diags) != 1 or len(comps) != 1:
        return None, "reject source with a separate diagnostic line and %d compile lines" % len(comps)
    if not _reject_line_re(stem).fullmatch(_norm(comps[0])):
        return None, "reject compile line asserts more than a failed compile"
    others = _unread_lines(lls, stem, [comps[0], diags[0]])
    if others:
        return None, "reject source named on %d more recipe lines" % len(others)
    flags, msg = diag_re.fullmatch(_norm(diags[0])).groups()
    fixed = _fixed_text(flags, msg)
    if fixed is None:
        return None, "diagnostic is a regex, not a fixed string"
    return {"printf": True, "name": name, "gate": gate, "stem": stem,
            "reject": True, "stderr": fixed, "nocase": bool(flags)}, None


def _noslash_compile_re(stem):
    s = re.escape(stem)
    return re.compile(
        r'@"?\$\(COMPILER\)"? build/%s\.goo -o build/%s(\.out)? '
        r'2>(?:/dev/null|build/%s\.cerr) \|\| '
        r'(?:\(echo "[^"]*"; exit 1\)'
        r'|\{ echo "[^"]*"; (?:cat build/%s\.cerr; )?exit 1; \})' % (s, s, s, s))


def _noslash_run_re(stem):
    s = re.escape(stem)
    return re.compile(
        r'@build/%s(\.out)?( 2>build/%s\.err)?; rc=\$\$\?; '
        r'if \[ \$\$rc -ne (\d+) \]; then echo "[^"]*"; (?:cat build/%s\.err; )?exit 1; fi'
        r'(?:; if ! grep -q(i?) +"([^"]+)" build/%s\.err; '
        r'then echo "[^"]*"; cat build/%s\.err; exit 1; fi)?' % (s, s, s, s, s))


def _noslash_run_source(gate, lls, stem, comps, nruns, name):
    """G3. A run line WITHOUT `./` (`build/S; rc=$$?` and `build/S.out ...`),
    which the `./` rule above never sees. Only the whole line is read, and only
    one shape of it: any other word on the line, a pipe, an argument, a second
    exit-code test, would be an assertion that the target does not hold."""
    if len(nruns) != 1 or len(comps) != 1:
        return None, ("run source with %d run lines and %d compile lines"
                      % (len(nruns), len(comps)))
    cm = _noslash_compile_re(stem).fullmatch(_norm(comps[0]))
    rm = _noslash_run_re(stem).fullmatch(_norm(nruns[0]))
    if not cm or not rm:
        return None, "run source whose compile or run line is not an exact shape"
    out_sfx, redirect, code, flags, msg = rm.groups()
    if (cm.group(1) or "") != (out_sfx or ""):
        return None, "run source runs a binary that the compile line does not write"
    others = _unread_lines(lls, stem, [comps[0], nruns[0]])
    if others:
        return None, "run source named on %d more recipe lines" % len(others)
    fixed = None
    if msg is not None:
        if not redirect:
            return None, "run source greps a stderr that it does not capture"
        fixed = _fixed_text(flags, msg)
        if fixed is None:
            return None, "diagnostic is a regex, not a fixed string"
    return {"printf": True, "name": name, "gate": gate, "stem": stem,
            "reject": False, "exit": code, "stderr": fixed,
            "nocase": bool(flags)}, None


# G5. The literal must be spelled the same in the recipe, in a single-quoted
# shell word, and in a Starlark string: no quote, `$`, backslash or backtick,
# and not empty (an empty capture is "no output", which one newline is not).
_STDOUT_LITERAL = r"[^\"'$\\`]+"


def _captured_stdout_re(stem):
    """G5: compile, `rc -ne 0`, then `out=$(./BIN)` and `!= "LIT"`, all on one
    logical line, matched in full. Two compile spellings occur in the
    Makefile; the caller checks that the run names the binary the compile
    writes."""
    s = re.escape(stem)
    compile_a = (r'"?\$\(COMPILER\)"? build/%s\.goo -o build/(?P<bin_a>%s(?:\.out)?) '
                 r'2>build/%s\.err' % (s, s, s))
    compile_b = (r'"?\$\(COMPILER\)"? -o build/(?P<bin_b>%s) build/%s\.goo '
                 r'> build/%s\.out 2> build/%s\.err' % (s, s, s, s))
    return re.compile(
        r'@(?:%s|%s); rc=\$\$\?; '
        r'if \[ \$\$rc -ne 0 \]; then echo "[^"]*"; cat build/%s\.err; exit 1; fi; '
        r'out=(?P<q>"?)\$\$\(\./build/(?P<run>[^ )]+)\)(?P=q); '
        r'if \[ "\$\$out" != "(?P<lit>%s)" \]; then echo "[^"]*"; exit 1; fi'
        % (compile_a, compile_b, s, _STDOUT_LITERAL))


# A recipe line that only deletes build outputs, so that a stale binary from an
# earlier run cannot pass the Make gate. A Bazel action starts from an empty
# output tree, so the line holds no assertion. `rm` without -f fails when the
# file is missing, which IS a check, so only `rm -f` is skipped.
_RM_STALE = re.compile(r"@rm -f( build/[A-Za-z0-9_.]+)+")


def _captured_stdout_source(gate, lls, stem, comps, runs, name):
    """G5. Return (target, None) or (None, reason).

    The target is STRICTER than the recipe in two ways, both on purpose:
    `$(...)` strips every trailing newline and ignores the exit status, and
    the fixture runner compares stdout byte for byte with LIT plus ONE newline
    and requires exit 0. A stricter target is red, never falsely green."""
    if len(comps) != 1 or len(runs) != 1 or comps[0] is not runs[0]:
        return None, "compares captured stdout on %d run and %d compile lines" % (
            len(runs), len(comps))
    m = _captured_stdout_re(stem).fullmatch(_norm(comps[0]))
    if not m:
        return None, "compares captured stdout in a shape this generator does not read"
    if m.group("run") != (m.group("bin_a") or m.group("bin_b")):
        return None, "compares the stdout of a binary that the compile line does not write"
    # The match ran on the normalised line, which makes each whitespace run
    # one space. A literal that normalising changed is not the recipe's.
    if '!= "%s"' % m.group("lit") not in comps[0]:
        return None, "compares captured stdout with a literal that holds a tab or a space run"
    others = [l for l in _unread_lines(lls, stem, [comps[0]])
              if not _RM_STALE.fullmatch(_norm(l))]
    if others:
        return None, "captured-stdout source named on more recipe lines"
    return {"printf": True, "name": name, "gate": gate, "stem": stem,
            "reject": False, "stdout": m.group("lit")}, None


def emit_stdout_target(t):
    """The lines of generated.bzl for a G5 target: a genrule that writes the
    expected stdout, and a goo_fixture (the compile/run split) that holds it."""
    label = '"//tests/probes/src:%s/%s.goo"' % (t["gate"], t["stem"])
    return [
        "    native.genrule(",
        '        name = "%s_expected",' % t["name"],
        '        outs = ["%s.expected.txt"],' % t["name"],
        "        cmd = \"printf '%%s\\\\n' '%s' > $@\"," % t["stdout"],
        "    )",
        "    goo_fixture(",
        '        name = "%s",' % t["name"],
        "        src = %s," % label,
        '        expected = ":%s_expected",' % t["name"],
        "    )",
    ]


def _accept_source(gate, lls, stem, comps, name):
    """Return (target, None) or (None, reason) for a source that is never run."""
    # G2: `if ! COMPILER -o build/S build/S.goo 2>build/S.err; then FAIL; fi`.
    # The compile must exit 0, which is all the recipe asks, and an accept test
    # asks that and more (a binary, no verifier noise).
    negated = (len(comps) == 1
               and _negated_accept_re(stem).fullmatch(_norm(comps[0])))
    if not negated:
        if not any(re.search(r"rc -ne 0", l) for l in comps):
            return None, "found 0 expected exit codes, need exactly one"
        if len(comps) != 1:
            return None, "compile-only source with %d compile lines" % len(comps)
        line = _norm(comps[0])
        if not _accept_line_re(stem).fullmatch(line):
            return None, "compile-only check asserts more than an accept test holds"
    # The line that writes the source, and comments, are not assertions.
    others = [l for l in lls
              if re.search(r"build/%s\b" % re.escape(stem), l)
              and l is not comps[0]
              and not re.search(r"> *build/%s\.goo" % re.escape(stem), l)
              and not l.strip().startswith("@#")]
    if others:
        return None, "compile-only source named on %d more recipe lines" % len(others)
    return {"printf": True, "accept": True, "name": name, "gate": gate,
            "stem": stem}, None


def parse_printf_source(gate, lls, stem):
    """Return (target_dict, None) or (None, reason) for ONE extracted source.

    A grep that no rule read is an assertion the target would drop, so a source
    with a `grep` on an unread line is refused, whichever rule built the target.
    """
    t, why = _parse_printf_source(gate, lls, stem)
    if not t:
        return None, why
    read = [l for l in lls
            if re.search(r"\./build/%s\b" % re.escape(stem), l)
            or (re.search(r"build/%s\.goo" % re.escape(stem), l) and "COMPILER" in l)]
    read += t.pop("read", [])
    stray = [l for l in _unread_lines(lls, stem, read) if "grep" in l]
    if stray:
        return None, "a grep on %d recipe lines that no rule reads (R139)" % len(stray)
    return t, None


def _parse_printf_source(gate, lls, stem):
    runs = [l for l in lls if re.search(r"\./build/%s\b" % re.escape(stem), l)]
    comps = [l for l in lls
             if re.search(r"build/%s\.goo" % re.escape(stem), l) and "COMPILER" in l]
    mine = runs + comps
    if not mine:
        return None, "no recipe line mentions this source"

    blob = " ".join(mine)
    name = ("%s__%s" % (gate, stem)).replace("-", "_").replace(".", "_")
    if re.search(r'"\$\$out"', blob):
        return _captured_stdout_source(gate, lls, stem, comps, runs, name)
    for pat, why in UNMODELLED:
        if re.search(pat, blob):
            return None, why
    if _alternation_outside_the_llvm_guard(blob):
        return None, "regex alternation in the diagnostic"

    msgs, nocase, regexes, unread = _diagnostics(mine, stem)
    if unread:
        return None, ("diagnostic grep is not in a form this generator reads "
                      "exactly (R139)")

    # A compile-reject source: the compile itself is asserted to fail.
    rejected = any(
        re.search(r"rc -eq 0", l) or re.search(r"-x build/%s\b" % re.escape(stem), l)
        or re.search(r"if \$\(COMPILER\)", l)
        for l in comps)
    if rejected:
        if not msgs:
            sep = _separate_line_reject(gate, lls, stem, comps, name)
            if sep is not None:
                t, why = sep
                if t:
                    t["read"] = [l for l in lls if _diag_line_re(stem).fullmatch(_norm(l))]
                return t, why
        if len(msgs) != 1:
            return None, "reject source with %d extractable diagnostics" % len(msgs)
        if msgs[0] in regexes:
            return None, "diagnostic is a regex, not a fixed string"
        return {"printf": True, "name": name, "gate": gate, "stem": stem,
                "reject": True, "stderr": msgs[0], "nocase": nocase}, None

    # A compile-only source: the recipe compiles it, asserts the compile
    # succeeded, and never runs it -- the accept side of a reject probe.
    if not runs:
        nruns = [l for l in lls
                 if re.match(r"@build/%s\b" % re.escape(stem), _norm(l))]
        if nruns:
            t, why = _noslash_run_source(gate, lls, stem, comps, nruns, name)
            if t:
                t["read"] = nruns
            return t, why
        return _accept_source(gate, lls, stem, comps, name)

    codes = sorted(set(re.findall(r"rc -ne (\d+)", " ".join(runs))))
    if len(codes) != 1:
        return None, "found %d expected exit codes, need exactly one" % len(codes)
    if len(msgs) > 1:
        return None, "%d diagnostics for one source" % len(msgs)
    if msgs and msgs[0] in regexes:
        return None, "diagnostic is a regex, not a fixed string"
    return {"printf": True, "name": name, "gate": gate, "stem": stem,
            "reject": False, "exit": codes[0],
            "stderr": msgs[0] if msgs else None, "nocase": nocase}, None


def parse_printf(gate, body, sources):
    """Yield (target|None, reason, stem) for every extracted source of a gate."""
    lls = logical_lines(body)
    for stem in sources:
        t, why = parse_printf_source(gate, lls, stem)
        yield t, why, stem


def main():
    census = sys.argv[1] if len(sys.argv) > 1 else "tests/probes/census.txt"
    wanted, printf_gates = [], []
    for line in open(census):
        cat, gate = line.split()
        if cat in ("golden", "example"):
            wanted.append(gate)
        elif cat == "printf":
            printf_gates.append(gate)

    targets, omitted = [], []
    for gate in wanted:
        t, why = parse(gate, recipe(gate))
        if t:
            targets.append(t)
        else:
            omitted.append((gate, why))

    # The printf category. One gate owns several sources, and each source is
    # judged on its own -- a gate is never all-or-nothing here.
    n_printf_src = 0
    # gate -> names of its generated targets, for the gates with NO refused
    # source: only those get a per-gate test_suite (below).
    suites = {}
    for gate in printf_gates:
        d = os.path.join(SRC_DIR, gate)
        if not os.path.isdir(d):
            # Refused by the extractor itself; it prints its own reason.
            continue
        # .goo only. The 3 extracted .go files are PACKAGE members of a
        # multi-file fixture, not programs to compile on their own, and a
        # stem taken from one would emit a label for a file that does not
        # exist.
        stems = sorted(f[:-4] for f in os.listdir(d) if f.endswith(".goo"))
        names, refused = [], False
        for t, why, stem in parse_printf(gate, recipe(gate), stems):
            n_printf_src += 1
            if t:
                targets.append(t)
                names.append(t["name"])
            else:
                omitted.append(("%s/%s" % (gate, stem), why))
                refused = True
        if names and not refused:
            suites[gate] = names

    print('"""GENERATED by tools/gen_probe_targets.py -- do not edit.')
    print("")
    print("Regenerate with:")
    print("    python3 tools/gen_probe_targets.py tests/probes/census.txt \\")
    print("        > tests/probes/generated.bzl")
    print("")
    print("tests/probes/targets_current.sh gates that this file is current.")
    print('"""')
    print("")
    print('load("//tools:goo_fixture.bzl", "goo_fixture")')
    print('load("//tools:goo_probe.bzl", "goo_expect_probe", "goo_probe", '
          '"goo_reject_probe")')
    print("")
    print("def generated_probes():")
    print('    """%d probes generated from the Makefile."""' % len(targets))
    for t in targets:
        if t.get("printf"):
            label = '"//tests/probes/src:%s/%s.goo"' % (t["gate"], t["stem"])
            if t.get("accept"):
                # On the compile/run split: the test reads the cached compile
                # result and does not list the compiler.
                print("    goo_fixture(")
                print('        name = "%s",' % t["name"])
                print("        src = %s," % label)
                print("        accept = True,")
                print("    )")
                continue
            if "stdout" in t:
                for line in emit_stdout_target(t):
                    print(line)
                continue
            if t["reject"]:
                print("    goo_reject_probe(")
                print('        name = "%s",' % t["name"])
                print("        src = %s," % label)
                print('        stderr_contains = "%s",' % t["stderr"].replace('"', '\\"'))
                if t["nocase"]:
                    print("        stderr_ignorecase = True,")
                print("    )")
                continue
            print("    goo_expect_probe(")
            print('        name = "%s",' % t["name"])
            print("        src = %s," % label)
            print("        exit_code = %s," % t["exit"])
            if t["stderr"]:
                print('        stderr_contains = "%s",' % t["stderr"].replace('"', '\\"'))
                if t["nocase"]:
                    print("        stderr_ignorecase = True,")
            print("    )")
            continue
        if t.get("reject"):
            print("    goo_reject_probe(")
            print('        name = "%s",' % t["name"])
            print('        src = "//examples:%s.goo",' % t["src"])
            print('        stderr_contains = "%s",' % t["stderr"].replace('"', '\\"'))
            print("    )")
            continue
        print("    goo_probe(")
        print('        name = "%s",' % t["name"])
        print('        src = "//examples:%s.goo",' % t["src"])
        print('        expected = "//examples:%s",' % t["expected"])
        if t["nng"]:
            print('        # Needs the far transport, so it needs NNG: phase 3c.')
            print('        tags = ["manual"],')
        print("    )")
    # One test_suite per printf gate whose EVERY source has a target, named
    # after the gate. It is the gate's bazel_target in tools/families.tsv. A
    # gate with a refused source gets none: a suite over part of its sources
    # would be a target that checks less than the gate.
    for gate in sorted(suites):
        print("    native.test_suite(")
        print('        name = "%s",' % gate.replace("-", "_"))
        print("        tests = [")
        for n in sorted(suites[gate]):
            print('            ":%s",' % n)
        print("        ],")
        print("    )")
    if not targets:
        print("    pass")

    for gate, why in omitted:
        print("OMITTED %-28s %s" % (gate, why), file=sys.stderr)
    print("generated %d targets, omitted %d of %d fixture gates + %d printf sources"
          % (len(targets), len(omitted), len(wanted), n_printf_src), file=sys.stderr)


if __name__ == "__main__":
    main()
