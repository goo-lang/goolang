#!/usr/bin/env python3
"""Run cppcheck over a compile database with more than one job, and prove that it lost nothing.

    cppcheck_parts.py --scan docs/misra/tools/scan.sh --db DB --jobs N --sarif OUT --log LOG
                      [--native-sarif] -- [more arguments for scan.sh]

cppcheck 2.13 (Ubuntu 24.04, CI) keeps one finding for each file, line and message, and all
MISRA messages have the same text. With -j above 1 it does so BEFORE the suppressions, so a
suppressed rule hides another rule on the same line: 1,068 of 2,734 findings were lost, with
exit status 0 (measured 2026-12-31). So that version gets one process with one job for each
part of the database. Its pass over all files does not run for a database (--project), with
one process or with more, so the parts lose no finding about two files.
A newer version (--native-sarif) gets one process with N jobs: there that pass runs, and it
needs all files. docs/misra/tools/misra_sorted.py makes its result independent of N.

findings_gate.py refuses only ADDITIONAL findings, so a loss would be green. Two proofs for
each process prevent that: its log names each file of its part, and CONTROL, a planted unit,
gives its finding. CONTROL breaks a suppressed rule on the same line, as in the case above.

The exit status is 0 only with both proofs. The log ends with one SCAN_EXIT line.
"""
import argparse
import json
import os
import subprocess
import sys
import tempfile

from cppcheck_xml_to_sarif import convert

CONTROL = "int {0}(int a);\nint {0}(int a)\n{{\n    int r = 0;\n    if (a > 1) return 1;\n    return r;\n}}\n"
CONTROL_NAME = "cppcheck_control_"
CONTROL_FINDING = ("misra-c2012-15.6", 5)
HIDDEN_RULE = "misra-c2012-15.5"


class LaneError(Exception):
    pass


def place(result):
    location = (result.get("locations") or [{}])[0].get("physicalLocation", {})
    region = location.get("region", {})
    return (location.get("artifactLocation", {}).get("uri", ""), region.get("startLine", 0),
            region.get("startColumn", 0), result.get("ruleId", ""), json.dumps(result, sort_keys=True))


class Part:
    """One cppcheck process: some units of the database, and one planted unit."""

    def __init__(self, number, entries, work, args, jobs):
        self.number, self.args = number, args
        self.output, self.log = (os.path.join(work, f"part-{number}.{x}") for x in ("out", "log"))
        control = os.path.join(work, f"{CONTROL_NAME}{number}.c")
        with open(control, "w", encoding="utf-8") as f:
            f.write(CONTROL.format(f"{CONTROL_NAME}{number}"))
        entries = entries + [{"directory": work, "file": control, "arguments": ["cc", "-c", control]}]
        self.units = {os.path.abspath(os.path.join(e.get("directory", "."), e["file"])) for e in entries}
        db = os.path.join(work, f"part-{number}.json")
        with open(db, "w", encoding="utf-8") as f:
            json.dump(entries, f)
        self.process = subprocess.Popen(
            [args.scan, self.log, "-j", str(jobs), f"--project={db}", f"--output-file={self.output}",
             "--output-format=sarif" if args.native_sarif else "--xml",
             f"--suppress={HIDDEN_RULE}:*{CONTROL_NAME}*", *args.more, "--"], stdout=subprocess.DEVNULL)

    def read_log(self):
        self.process.wait()
        try:
            with open(self.log, encoding="utf-8", errors="replace") as f:
                return f.read().splitlines()
        except OSError as e:
            raise LaneError(f"process {self.number} wrote no log: {e}") from e

    def document(self, log):
        """The SARIF of this part without the planted finding. Raises when a proof fails."""
        status = [line.split("=", 1)[1] for line in log if line.startswith("SCAN_EXIT=")]
        if status != ["0"]:
            raise LaneError(f"process {self.number} ended with {', '.join(status) or 'no status'}")
        checked = {os.path.abspath(line[len("Checking "):].split(" ...")[0].split(": ")[0])
                   for line in log if line.startswith("Checking ")}
        missing = sorted(self.units - checked)
        if missing:
            raise LaneError(f"process {self.number} did not check {len(missing)} files: {', '.join(missing[:5])}")
        try:
            if self.args.native_sarif:
                with open(self.output, encoding="utf-8") as f:
                    document = json.load(f)
            else:
                document = convert(self.output)
            results = [r for run in document["runs"] for r in run["results"]]
        except (OSError, ValueError, KeyError, SyntaxError) as e:
            raise LaneError(f"process {self.number} gave no result: {e}") from e
        planted = [r for r in results if CONTROL_NAME in place(r)[0]]
        if not any((r["ruleId"], place(r)[1]) == CONTROL_FINDING for r in planted):
            raise LaneError(f"process {self.number} lost the planted finding {CONTROL_FINDING[0]}, so it can lose others")
        document["runs"] = document["runs"][:1]
        document["runs"][0]["results"] = [r for r in results if r not in planted]
        return document


def join(documents):
    """One document with each finding once, in an order that no job decides."""
    run = documents[0]["runs"][0]
    results = {place(r): r for d in documents for r in d["runs"][0]["results"]}
    run["results"] = [results[key] for key in sorted(results)]
    rules = {json.dumps(r, sort_keys=True): r for d in documents
             for r in d["runs"][0]["tool"]["driver"].get("rules", [])}
    if rules:
        if any("ruleIndex" in r for r in run["results"]):
            raise LaneError("a finding names its rule by a position, and the order of the rules changes here")
        run["tool"]["driver"]["rules"] = [rules[key] for key in sorted(rules)]
    return documents[0]


def main(argv):
    p = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    for name in ("--scan", "--db", "--sarif", "--log"):
        p.add_argument(name, required=True)
    p.add_argument("--jobs", type=int, required=True)
    p.add_argument("--native-sarif", action="store_true")
    p.add_argument("more", nargs="*")
    args = p.parse_args(argv)
    log, error = [], None
    with tempfile.TemporaryDirectory(prefix="parts.", dir=os.path.dirname(os.path.abspath(args.sarif))) as work:
        try:
            with open(args.db, encoding="utf-8") as f:
                entries = json.load(f)
            if not entries:
                raise LaneError(f"{args.db} has no units")
            n = 1 if args.native_sarif else min(max(args.jobs, 1), len(entries))
            parts = [Part(i, entries[i::n], work, args, args.jobs if args.native_sarif else 1) for i in range(n)]
            logs = [part.read_log() for part in parts]
            log = [line for lines in logs for line in lines if not line.startswith("SCAN_EXIT=")]
            document = join([part.document(lines) for part, lines in zip(parts, logs)])
            with open(args.sarif, "w", encoding="utf-8") as f:
                json.dump(document, f, indent=1)
        except (LaneError, OSError, ValueError) as e:
            error = e
    with open(args.log, "w", encoding="utf-8") as f:
        f.writelines(line + "\n" for line in log if CONTROL_NAME not in line)
        f.write(f"cppcheck_parts: {error}\nSCAN_EXIT=refused\n" if error else "SCAN_EXIT=0\n")
    if error:
        print(f"cppcheck_parts: {error}", file=sys.stderr)
    return 1 if error else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
