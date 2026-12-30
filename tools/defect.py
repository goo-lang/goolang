#!/usr/bin/env -S python3 -I
"""Plant a known defect in a copy of a source file, and check that a test finds it.

tools/goo_defect.bzl runs both commands:

  defect.py plant SOURCE OUT OLD NEW [OLD NEW ...]
      Write SOURCE to OUT with each edit. Each OLD must occur exactly once, so a
      change of the source cannot turn a defect into no defect without a message.

  defect.py judge PROGRAM TEXT
      Run PROGRAM, a suite of tests/unit/goo_check.h. The defect counts as found only
      if the reason is TEXT: a failed check contains TEXT, or a signal or the runtime
      stopped the program in a row that contains TEXT. TEXT must name one check or row.
"""

import pathlib
import re
import subprocess
import sys

FAILED = 1
MISUSE = 2


def lines_of(text, part):
    """The line of each match, with matches that overlap."""
    return [text.count("\n", 0, m.start()) + 1 for m in re.finditer(f"(?={re.escape(part)})", text)]


def plant(source, out, edits):
    text = pathlib.Path(source).read_text(encoding="utf-8")
    for old, new in zip(edits[::2], edits[1::2]):
        if not old or old == new:
            return f"{source}: an edit must change a text that is not empty: {old!r}"
        lines = lines_of(text, old)
        if len(lines) != 1:
            where = f" (lines {', '.join(map(str, lines))})" if lines else ""
            return f"{source}: the text of the defect occurs {len(lines)} times{where}, not once: {old!r}"
        text = text.replace(old, new)
    pathlib.Path(out).write_text(text, encoding="utf-8")
    return None


def was_stopped(status, lines):
    """True if the suite gave no verdict: a signal, or a fatal error or a panic of the runtime."""
    return status < 0 or (status == 2 and any(line.startswith(("fatal error: ", "panic: ")) for line in lines))


def judge(program, text):
    result = subprocess.run([program], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, check=False)
    output = result.stdout.decode("utf-8", "replace")
    print(output)
    if result.returncode == 0:
        return "MISSED: the program passes with the defect"
    lines = output.splitlines()
    checks = [line for line in lines if line.startswith("  FAIL: ")]
    rows = [line for line in lines if line.startswith("=== Row ")]
    reasons = checks
    if was_stopped(result.returncode, lines):
        reasons = checks + rows[-1:]
    elif result.returncode != 1:
        return f"no proof: the program ended with status {result.returncode}, and a failed check gives 1"
    if not any(text in reason for reason in reasons):
        return f"no proof: the program failed, but not because of {text!r}"
    named = {line for line in checks if text in line} or {line for line in rows if text in line}
    if len(named) != 1:
        return f"no proof: {text!r} is in {len(named)} different lines, so it names no single check or row"
    return None


def main(args):
    if len(args) >= 5 and args[0] == "plant" and len(args) % 2 == 1:
        problem = plant(args[1], args[2], args[3:])
        if problem:
            print(f"defect.py: {problem}", file=sys.stderr)
    elif len(args) == 3 and args[0] == "judge" and args[2]:
        problem = judge(args[1], args[2])
        print(f"defect.py: {problem or 'found'}")
    else:
        print(__doc__, file=sys.stderr)
        return MISUSE
    return FAILED if problem else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
