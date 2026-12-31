#!/usr/bin/env python3
"""Run the control families of tools/families.tsv in CI and report each one.

  family_ci.py plan --parts N                      which part holds which family
  family_ci.py run --part I --parts N --out DIR    run one part, write its result file
  family_ci.py report DIR --parts N                judge all parts, write the summary
  family_ci.py quarantine [--nightly]              check tools/family_quarantine.tsv

tools/family_parity.sh gives the verdict of one family. This tool divides the
families, keeps the verdicts and decides which of them block.

A part holds units. A unit is a whole family, or a piece of a long one: some of its
gates, by name. The `pieces` column of tools/family_times.tsv divides a family.
"""
import argparse
import collections
import datetime
import json
import os
import re
import shlex
import shutil
import statistics
import subprocess
import sys
import tempfile
import time

PASS, FAIL, QUARANTINED, BROKEN = "PASS", "FAIL", "QUARANTINED", "BROKEN ON MAIN"
STATES = (PASS, FAIL, QUARANTINED, BROKEN)
# The events that test a change before it is on main, so a base commit exists.
# On any other event, for example the nightly, a red gate is always a failure.
COMPARED_EVENTS = ("pull_request", "merge_group")
MAX_QUARANTINE_DAYS = 14
TAIL_LINES = 15
QUARANTINE_COLUMNS = ["gate", "issue", "added", "last_day", "reason"]
PASS_LINE = re.compile(r"^PASS ([^\s:]+): ", re.MULTILINE)
FAIL_LINE = re.compile(r"^FAIL ([^\s:]+): (.*)$", re.MULTILINE)
SUMMARY_LINE = re.compile(r"^family_parity: family=.* pass=\d+ fail=(\d+) skipped=\d+$", re.MULTILINE)
REPAIRS = (
    "Then do one of these repairs:",
    "(a) The patch is stale. Refresh the patch.",
    "(b) The gate does not catch its defect now. Repair the gate.",
    "(c) The result changes between runs. Add a row to tools/family_quarantine.tsv with an issue.",
)


class ToolError(Exception):
    """The tool cannot do its work. This is never a verdict about a gate."""


# ---------------------------------------------------------------------------
# The tables.
# ---------------------------------------------------------------------------
def read_rows(path):
    """The rows of a TSV file, without blank lines and comments. The first is the header."""
    try:
        with open(path, encoding="utf-8") as f:
            return split_rows(f.read())
    except (OSError, UnicodeDecodeError) as e:
        raise ToolError(f"cannot read {path}: {e}") from e


def split_rows(text):
    lines = text.splitlines()
    return [line.split("\t") for line in lines if line.strip() and not line.startswith("#")]


def read_gates(path):
    """gate -> (family, bazel_target, red_control)."""
    return gate_table(read_rows(path), path)


def gate_table(rows, path):
    gates = {}
    for row in rows[1:]:
        if len(row) != 4:
            raise ToolError(f"{path}: a row needs 4 columns: {row}")
        gates[row[0]] = tuple(row[1:])
    return gates


def read_gates_of(root, commit):
    """The gates of another commit of the repository."""
    name = f"{commit}:tools/families.tsv"
    done = subprocess.run(["git", "-C", root, "show", name], env=clean_env(),
                          capture_output=True, text=True)
    if done.returncode != 0:
        raise ToolError(f"cannot read {name}: {done.stderr.strip()}")
    return gate_table(split_rows(done.stdout), name)


def uncontrolled_gates(gates):
    return sorted(gate for gate, row in gates.items() if not is_migrated(row))


def is_migrated(row):
    return "-" not in row[1:]


def migrated_families(path):
    """family -> its gates that have a red control. family_parity.sh refuses the others."""
    families = {}
    for gate, row in read_gates(path).items():
        if is_migrated(row):
            families.setdefault(row[0], []).append(gate)
    if not families:
        raise ToolError(f"{path} has no migrated family: there is nothing to check")
    return families


def unmigrated_families(path):
    all_families = {row[0] for row in read_gates(path).values()}
    return sorted(all_families - set(migrated_families(path)))


def read_times(path):
    try:
        return {row[0]: int(row[1]) for row in read_rows(path)[1:]}
    except (IndexError, ValueError) as e:
        raise ToolError(f"{path}: a row needs a family and whole seconds: {e}") from e


def read_pieces(path):
    """family -> the number of pieces, for the families that the table divides."""
    try:
        pieces = {row[0]: int(row[2]) for row in read_rows(path)[1:] if len(row) > 2}
    except ValueError as e:
        raise ToolError(f"{path}: the pieces of a family are a whole number: {e}") from e
    return {family: n for family, n in pieces.items() if n != 1}


def parse_day(text):
    if not re.fullmatch(r"\d{4}-\d{2}-\d{2}", text):
        raise ValueError(f"'{text}' is not a date YYYY-MM-DD")
    return datetime.date.fromisoformat(text)


def check_row(row, gates, today):
    """The quarantine entry of one row. Raises ValueError with the reason."""
    if len(row) != len(QUARANTINE_COLUMNS):
        raise ValueError(f"needs {len(QUARANTINE_COLUMNS)} columns with tabs")
    entry = dict(zip(QUARANTINE_COLUMNS, (cell.strip() for cell in row)))
    if entry["gate"] not in gates:
        raise ValueError("tools/families.tsv has no such gate")
    if not re.fullmatch(r"#\d+", entry["issue"]):
        raise ValueError("needs an issue number, for example #123")
    added, last = parse_day(entry["added"]), parse_day(entry["last_day"])
    # One day of margin: an author east of UTC is a day ahead of the runner.
    if added > today + datetime.timedelta(days=1):
        raise ValueError("the date added is in the future")
    if not 0 <= (last - added).days <= MAX_QUARANTINE_DAYS:
        raise ValueError(f"last_day must be 0 to {MAX_QUARANTINE_DAYS} days after added")
    if not entry["reason"]:
        raise ValueError("needs a reason")
    entry["expired"] = today > last
    return entry


def read_quarantine(path, families_path):
    """(gate -> entry, errors). A row with an error quarantines nothing."""
    rows, gates = read_rows(path), read_gates(families_path)
    entries, errors = {}, []
    if not rows or rows[0] != QUARANTINE_COLUMNS:
        return entries, [f"{path}: the header must be {' '.join(QUARANTINE_COLUMNS)}, with tabs"]
    today = datetime.date.today()
    for row in rows[1:]:
        try:
            entry = check_row(row, gates, today)
            if entry["gate"] in entries:
                raise ValueError("a second row for the gate")
        except ValueError as e:
            errors.append(f"{path}: gate '{row[0]}': {e}")
            continue
        entries[entry["gate"]] = entry
    return entries, errors


# ---------------------------------------------------------------------------
# Plan.
# ---------------------------------------------------------------------------
Unit = collections.namedtuple("Unit", "family gates pieces")


def divide(families, pieces):
    """name -> Unit. The pieces of a family hold each of its gates exactly once."""
    units = {}
    for family, gates in families.items():
        n = pieces.get(family, 1)
        if not 1 <= n <= len(gates):
            raise ToolError(f"family '{family}' has {len(gates)} gates and cannot have {n} pieces")
        for i in range(n):
            name = family if n == 1 else f"{family} ({i + 1} of {n})"
            units[name] = Unit(family, gates[i::n], n)
    return units


def unit_times(units, times):
    return {name: times[u.family] / u.pieces for name, u in units.items() if u.family in times}


def read_units(root):
    """The units of a tree, from its two tables."""
    return divide(migrated_families(os.path.join(root, "tools", "families.tsv")),
                  read_pieces(os.path.join(root, "tools", "family_times.tsv")))


def read_plan(root, parts):
    """(units, their times, the names of the units of each part)."""
    units = read_units(root)
    times = unit_times(units, read_times(os.path.join(root, "tools", "family_times.tsv")))
    return units, times, plan(list(units), times, parts)


def cost_of(times):
    """The seconds of a family. One that is not in the table gets the median."""
    default = statistics.median(times.values()) if times else 1
    return lambda family: times.get(family, default)


def plan(families, times, parts):
    """Divide the families into parts: the longest first, each to the part with the least time."""
    if parts < 1:
        raise ToolError("--parts must be 1 or more")
    cost = cost_of(times)
    loads = [0] * parts
    result = [[] for _ in range(parts)]
    for family in sorted(families, key=lambda f: (-cost(f), f)):
        i = loads.index(min(loads))
        result[i].append(family)
        loads[i] += cost(family)
    if sorted(f for part in result for f in part) != sorted(families):
        raise ToolError("the plan does not hold each family exactly once")
    return result


# ---------------------------------------------------------------------------
# Run.
# ---------------------------------------------------------------------------
def clean_env():
    # A GIT_DIR from a hook points git at another repository. FP_ROOT and
    # FAMILIES_TSV would point the base run at the tree of the pull request.
    drop = ("GIT_DIR", "GIT_WORK_TREE", "FP_ROOT", "FAMILIES_TSV")
    return {k: v for k, v in os.environ.items() if k not in drop}


def parity(root, family, only=()):
    """Run family_parity.sh of one tree, for the gates `only` or for all of the family.
    Returns (exit status, output) and shows the output."""
    script = os.path.join(root, "tools", "family_parity.sh")
    selection = ["--only", ",".join(only)] if only else []
    lines = []
    try:
        with subprocess.Popen([script, family, "--bazel-only", *selection], cwd=root, env=clean_env(),
                              stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                              text=True, errors="replace") as proc:
            for line in proc.stdout:
                sys.stdout.write(line)
                sys.stdout.flush()
                lines.append(line)
    except OSError as e:
        return 127, f"cannot run {script}: {e}\n"
    return proc.returncode, "".join(lines)


def named_failures(rc, output):
    """gate -> FAIL text, or None when the FAIL lines do not account for the failure."""
    failed = dict(FAIL_LINE.findall(output))
    summary = SUMMARY_LINE.search(output)
    if rc != 1 or not failed or not summary or int(summary[1]) != len(failed):
        return None
    return failed


class BaseTree:
    """A worktree of the base commit, made at the first failure and used for each later one."""

    def __init__(self, root, commit, out):
        self.root, self.commit, self.out, self.parent, self.path = root, commit, out, None, None

    def git(self, *args):
        done = subprocess.run(["git", "-C", self.root, *args], env=clean_env(),
                              capture_output=True, text=True)
        if done.returncode != 0:
            raise ToolError(f"git {' '.join(args)}: {done.stderr.strip()}")

    def failures(self, family, gates):
        """Which of the gates fail on the base commit. Empty when the base gives no clear answer."""
        if self.path is None:
            # Not in /tmp, which can be RAM: Bazel builds in this tree.
            self.parent = tempfile.mkdtemp(prefix="family-base.", dir=self.out)
            path = os.path.join(self.parent, "tree")
            self.git("worktree", "add", "--detach", path, self.commit)
            self.path = path
        # By name, because a gate can be in another piece of the family there.
        there = read_gates(os.path.join(self.path, "tools", "families.tsv"))
        known = [g for g in gates if g in there and there[g][0] == family]
        if not known:
            return set()
        print(f"--- {family} on the base commit {self.commit}", flush=True)
        rc, output = parity(self.path, family, known)
        return set(dict(FAIL_LINE.findall(output))) if rc == 1 else set()

    def remove(self):
        if self.parent is None:
            return
        try:
            if self.path is not None:
                self.git("worktree", "remove", "--force", self.path)
        except ToolError as e:
            print(f"::warning::{escape(str(e))}")
        shutil.rmtree(self.parent, ignore_errors=True)


def judge(root, name, unit, gates, quarantine, base):
    """One unit: run it and give it a state. `gates` is the table of the pull request."""
    started = time.monotonic()
    family = unit.family
    rc, output = parity(root, family, unit.gates if unit.pieces > 1 else ())
    entry = {"family": name, "state": PASS, "exit": rc, "gates": [], "note": ""}
    if rc == 0:
        # Exit status 0 says that no gate failed. It does not say that each gate ran.
        silent = sorted(set(unit.gates) - set(PASS_LINE.findall(output)))
        if silent:
            entry["state"] = FAIL
            entry["note"] = f"family_parity.sh gave no verdict for: {', '.join(silent)}"
    else:
        entry["state"] = FAIL
        failed = named_failures(rc, output)
        if failed is None or not set(failed) <= set(unit.gates):
            entry["note"] = (f"family_parity.sh gave exit status {rc} and its FAIL lines do not "
                             "account for the failure. Last lines:\n"
                             + "\n".join(output.splitlines()[-TAIL_LINES:]))
        else:
            entry["state"], states = classify(family, failed, quarantine, base, entry)
            entry["gates"] = [{"gate": g, "state": states[g], "line": text, "patch": gates[g][2]}
                              for g, text in failed.items()]
    entry["seconds"] = round(time.monotonic() - started)
    return entry


def classify(family, failed, quarantine, base, entry):
    """(state of the family, gate -> state) for failures that the FAIL lines name."""
    states = {g: QUARANTINED if g in quarantine else FAIL for g in failed}
    blocking = [g for g in failed if states[g] == FAIL]
    if not blocking:
        return QUARANTINED, states
    if base is None:
        return FAIL, states
    try:
        on_base = base.failures(family, blocking)
    except ToolError as e:
        entry["note"] = f"The run on the base commit failed: {e}"
        return FAIL, states
    states.update({g: BROKEN for g in blocking if g in on_base})
    return (FAIL if FAIL in states.values() else BROKEN), states


def result_path(out, part, parts):
    return os.path.join(out, f"part-{part}-of-{parts}.json")


def write_result(path, result):
    # By rename: a part that is stopped must leave a whole file or none.
    with open(path + ".tmp", "w", encoding="utf-8") as f:
        json.dump(result, f, indent=1)
    os.replace(path + ".tmp", path)


def cmd_run(args):
    root = args.root
    families_path = os.path.join(root, "tools", "families.tsv")
    gates = read_gates(families_path)
    units, _, parts = read_plan(root, args.parts)
    if not 1 <= args.part <= args.parts:
        raise ToolError(f"--part must be 1 to {args.parts}")
    # A bad row quarantines nothing here, and `report` fails on it.
    quarantine, _ = read_quarantine(os.path.join(root, "tools", "family_quarantine.tsv"), families_path)

    base = None
    event = os.environ.get("GITHUB_EVENT_NAME")
    if event in COMPARED_EVENTS:
        if not args.base:
            raise ToolError(f"a {event} run needs --base")
        base = BaseTree(root, args.base, os.path.abspath(args.out))

    os.makedirs(args.out, exist_ok=True)
    path = result_path(args.out, args.part, args.parts)
    result = {"part": args.part, "parts": args.parts, "complete": False, "families": []}
    write_result(path, result)
    dirty = ""
    try:
        for family in parts[args.part - 1]:
            print(f"::group::family_parity {family}", flush=True)
            if dirty:
                entry = {"family": family, "state": FAIL, "exit": None, "gates": [], "seconds": 0,
                         "note": f"Not run. The tree still holds the defect of family '{dirty}'."}
            else:
                entry = judge(root, family, units[family], gates, quarantine, base)
                if "CANNOT REVERT" in entry["note"]:
                    dirty = family
            print("::endgroup::")
            print(f"{entry['state']}  {family}", flush=True)
            result["families"].append(entry)
            write_result(path, result)
    finally:
        if base is not None:
            base.remove()
    result["complete"] = True
    write_result(path, result)
    return 1 if any(e["state"] == FAIL for e in result["families"]) else 0


# ---------------------------------------------------------------------------
# Report.
# ---------------------------------------------------------------------------
def load_part(path, part, parts):
    """The result of one part, or ValueError when the file cannot be trusted."""
    try:
        with open(path, encoding="utf-8") as f:
            result = json.load(f)
    except OSError as e:
        raise ValueError(f"no result file ({e.strerror})") from e
    try:
        if (result["part"], result["parts"]) != (part, parts):
            raise ValueError("the file is for another part")
        for e in result["families"]:
            if e["state"] not in STATES or not isinstance(e["family"], str) \
                    or not isinstance(e["note"], str):
                raise ValueError("a family entry is damaged")
            for g in e["gates"]:
                if g["state"] not in STATES or not all(isinstance(g[k], str) for k in ("gate", "patch", "line")):
                    raise ValueError("a gate entry is damaged")
        result["complete"] = result["complete"] is True
    except (KeyError, TypeError) as e:
        raise ValueError(f"the file is damaged ({e!r})") from e
    return result


def collect(out, parts, families):
    """(family -> entry, problems). A family with no trusted result is not in the map."""
    entries, problems = {}, []
    for part in range(1, parts + 1):
        try:
            result = load_part(result_path(out, part, parts), part, parts)
        except ValueError as e:
            problems.append(f"part {part} of {parts}: {e}")
            continue
        if not result["complete"]:
            problems.append(f"part {part} of {parts} did not complete")
        for entry in result["families"]:
            name = entry["family"]
            if name in entries or name not in families:
                problems.append(f"part {part} of {parts}: unexpected or second result for '{name}'")
                entry = dict(entry, state=FAIL)
            entries[name] = entry
    for name in sorted(set(families) - set(entries)):
        problems.append(f"family '{name}' has no result")
    return entries, problems


def repeat_command(unit, failed):
    """The command that runs a unit again: its failed gates, or all of it when none is known."""
    only = [g["gate"] for g in failed] or (unit.gates if unit.pieces > 1 else [])
    selection = f" --only {shlex.quote(','.join(only))}" if only else ""
    return f"./tools/family_parity.sh {shlex.quote(unit.family)} --bazel-only{selection}"


def escape(text):
    """For the message of a workflow command, which is one line."""
    return text.replace("%", "%25").replace("\r", "%0D").replace("\n", "%0A")


def cell(text):
    return text.replace("|", "\\|").replace("\n", " ")


def summary_row(name, entry, unit):
    if entry is None:
        return f"| {FAIL} (no result) | {cell(name)} | | | `{repeat_command(unit, [])}` |"
    bad = entry["gates"]
    gates = "<br>".join(f"{cell(g['gate'])} ({g['state']})" for g in bad)
    patches = "<br>".join(cell(g["patch"]) for g in bad)
    command = "" if entry["state"] == PASS else f"`{repeat_command(unit, bad)}`"
    return f"| {entry['state']} | {cell(name)} | {gates} | {patches} | {command} |"


def annotation(name, entry, unit, quarantine):
    """The ::error or ::warning line of one unit that did not pass."""
    level = "error" if entry["state"] == FAIL else "warning"
    lines = [f"family_parity '{name}': {entry['state']}"]
    for g in entry["gates"]:
        lines.append(f"{g['gate']} ({g['state']}), patch {g['patch']}: {g['line']}")
        if g["gate"] in quarantine:
            row = quarantine[g["gate"]]
            expired = ", expired" if row["expired"] else ""
            lines.append(f"quarantine: {row['issue']}, last day {row['last_day']}{expired}")
    if entry["note"]:
        lines.append(entry["note"])
    lines.append(f"To repeat the failure: {repeat_command(unit, entry['gates'])}")
    if entry["state"] == FAIL:
        lines.extend(REPAIRS)
    return f"::{level}::{escape(chr(10).join(lines))}"


def quarantine_notes(entries, units, quarantine):
    """A quarantined gate that passed: its row has no more use."""
    notes = []
    for name, unit in units.items():
        entry = entries.get(name)
        # Only a PASS, or a failure that the FAIL lines account for, shows that a gate passed.
        if entry is None or not (entry["state"] == PASS or entry["gates"]):
            continue
        failed = {g["gate"] for g in entry["gates"]}
        notes += [f"Quarantined gate {g} passed. Remove its row from tools/family_quarantine.tsv."
                  for g in unit.gates if g in quarantine and g not in failed]
    return notes


def uncontrolled_lines(gates, base):
    """(summary lines, warnings) about the gates that no red control checks."""
    skipped = uncontrolled_gates(gates)
    tally = f"Gates: {len(gates)}, with a red control: {len(gates) - len(skipped)}, SKIP: {len(skipped)}."
    warnings = []
    if base is not None:
        before = uncontrolled_gates(base)
        tally += f" The base has {len(before)}."
        # By name: a count hides a new gap when an old one closes.
        new = sorted(set(skipped) - set(before))
        if new:
            warnings.append(f"New SKIP: {', '.join(new)}. No red control shows that these gates can "
                            "fail. Add a control to tools/teeth/ and to tools/families.tsv.")
    return [tally, f"SKIP (no red control): {', '.join(skipped) or 'none'}"], warnings


def cmd_report(args):
    families_path = os.path.join(args.root, "tools", "families.tsv")
    units = read_units(args.root)
    not_run = unmigrated_families(families_path)
    quarantine, errors = read_quarantine(os.path.join(args.root, "tools", "family_quarantine.tsv"),
                                         families_path)
    entries, problems = collect(args.dir, args.parts, units)
    problems += errors
    notes = quarantine_notes(entries, units, quarantine)
    skip_lines, warnings = uncontrolled_lines(read_gates(families_path),
                                              read_gates_of(args.root, args.base) if args.base else None)

    names = sorted(set(units) | set(entries))
    # A result with a name that no unit has is a problem already. It still needs its row.
    units.update((name, Unit(name, [], 1)) for name in entries if name not in units)
    counts = {s: sum(e["state"] == s for e in entries.values()) for s in STATES}
    summary = ["### family parity, all families", "",
               ", ".join(f"{s}: {n}" for s, n in counts.items()), "", *skip_lines, "",
               "| State | Family | Gate | Patch | Command to repeat |", "|---|---|---|---|---|"]
    summary += [summary_row(name, entries.get(name), units[name]) for name in names]
    summary.append("")
    summary.append(f"Not run, no migrated gate: {len(not_run)} families. {', '.join(not_run)}")
    summary += [f"- {line}" for line in problems + warnings + notes]
    if counts[FAIL]:
        summary += ["", *REPAIRS]
    text = "\n".join(summary) + "\n"

    print(text)
    for name, entry in sorted(entries.items()):
        if entry["state"] != PASS:
            print(annotation(name, entry, units[name], quarantine))
    for problem in problems:
        print(f"::error::{escape(problem)}")
    for warning in warnings:
        print(f"::warning::{escape(warning)}")
    for note in notes:
        print(f"::notice::{escape(note)}")
    if os.environ.get("GITHUB_STEP_SUMMARY"):
        with open(os.environ["GITHUB_STEP_SUMMARY"], "a", encoding="utf-8") as f:
            f.write(text)
    return 1 if problems or counts[FAIL] else 0


def cmd_quarantine(args):
    entries, errors = read_quarantine(os.path.join(args.root, "tools", "family_quarantine.tsv"),
                                      os.path.join(args.root, "tools", "families.tsv"))
    if args.nightly:
        errors += [f"gate {g}: the quarantine expired on {e['last_day']} ({e['issue']})"
                   for g, e in entries.items() if e["expired"]]
    for error in errors:
        print(f"::error::{escape(error)}")
    print(f"family_quarantine: {len(entries)} rows, {len(errors)} errors")
    return 1 if errors else 0


def cmd_plan(args):
    _, times, parts = read_plan(args.root, args.parts)
    cost = cost_of(times)
    for i, part in enumerate(parts, 1):
        print(f"part {i}: {len(part)} families or pieces, {sum(map(cost, part)):.0f} s")
        for family in part:
            print(f"  {family}")
    return 0


def main(argv):
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--root", default=os.path.dirname(os.path.dirname(os.path.abspath(__file__))),
                        help="repository root")
    sub = parser.add_subparsers(dest="command", required=True)
    p = sub.add_parser("plan")
    p.add_argument("--parts", type=int, required=True)
    p.set_defaults(func=cmd_plan)
    p = sub.add_parser("run")
    p.add_argument("--part", type=int, required=True)
    p.add_argument("--parts", type=int, required=True)
    p.add_argument("--out", required=True)
    p.add_argument("--base", help="base commit of a pull request or a queued merge")
    p.set_defaults(func=cmd_run)
    p = sub.add_parser("report")
    p.add_argument("dir")
    p.add_argument("--parts", type=int, required=True)
    p.add_argument("--base", help="commit to compare the gates without a red control with")
    p.set_defaults(func=cmd_report)
    p = sub.add_parser("quarantine")
    p.add_argument("--nightly", action="store_true")
    p.set_defaults(func=cmd_quarantine)
    args = parser.parse_args(argv)
    args.root = os.path.abspath(args.root)
    try:
        return args.func(args)
    except ToolError as e:
        print(f"::error::family_ci: {escape(str(e))}")
        return 2


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
