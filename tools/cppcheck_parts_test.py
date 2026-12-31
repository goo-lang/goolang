#!/usr/bin/env python3
"""Tests of tools/cppcheck_parts.py with a stand-in for scan.sh, so no cppcheck is needed."""
import json
import os
import shutil
import subprocess
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
TOOL = os.path.join(HERE, "cppcheck_parts.py")

# scan.sh LOG -j N --project=DB --output-file=OUT [...] --: one finding of rule 15.6 for each
# unit. LOSE names a unit without a finding, SKIP a unit that no log line names.
SCAN = r'''#!/usr/bin/env python3
import json, os, sys
log, args = sys.argv[1], sys.argv[2:]
get = lambda name: next(a.split("=", 1)[1] for a in args if a.startswith(name + "="))
units = [os.path.join(e["directory"], e["file"]) for e in json.load(open(get("--project")))]
miss = lambda name, unit: os.environ.get(name) and os.environ[name] in unit
with open(os.path.join(os.path.dirname(os.path.abspath(__file__)), "calls"), "a") as f:
    f.write(args[args.index("-j") + 1] + "\n")
found = [u for u in units if not miss("LOSE", u)]
if "--xml" in args:
    text = '<results version="2"><cppcheck version="2.13.0"/><errors>' + "".join(
        '<error id="misra-c2012-15.6" severity="style" msg="m"><location file="%s" line="5" column="0"/></error>' % u
        for u in found) + "</errors></results>"
else:
    text = json.dumps({"version": "2.1.0", "runs": [{"tool": {"driver": {"name": "Cppcheck", "rules": []}}, "results": [
        {"ruleId": "misra-c2012-15.6", "message": {"text": "m"}, "locations": [{"physicalLocation": {
            "artifactLocation": {"uri": u}, "region": {"startLine": 5}}}]} for u in found[::-1]]}]})
if os.environ.get("NO_OUTPUT") is None:
    open(get("--output-file"), "w").write(text)
with open(log, "w") as f:
    f.writelines("Checking %s ...\n" % u for u in units if not miss("SKIP", u))
    f.write("SCAN_EXIT=%s\n" % os.environ.get("EXIT", "0"))
'''


class Lane(unittest.TestCase):
    def setUp(self):
        self.dir = tempfile.mkdtemp(prefix="cppcheck-parts.")
        self.addCleanup(shutil.rmtree, self.dir, True)
        self.scan = os.path.join(self.dir, "scan.sh")
        with open(self.scan, "w") as f:
            f.write(SCAN)
        os.chmod(self.scan, 0o755)
        self.units = [f"unit{i}.c" for i in range(9)]

    def lane(self, jobs=4, native=False, **env):
        db = os.path.join(self.dir, "db.json")
        with open(db, "w") as f:
            json.dump([{"directory": self.dir, "file": u, "arguments": ["cc", "-c", u]} for u in self.units], f)
        out = [os.path.join(self.dir, n) for n in ("out.sarif", "run.log")]
        for path in out:
            if os.path.exists(path):
                os.remove(path)
        done = subprocess.run([sys.executable, TOOL, "--scan", self.scan, "--db", db, "--jobs", str(jobs),
                               "--sarif", out[0], "--log", out[1], *(["--native-sarif"] if native else []), "--", "--x"],
                              env={**os.environ, **env}, capture_output=True, text=True)
        self.log, self.sarif = self.read(out[1]), json.loads(self.read(out[0]) or "null")
        return done

    @staticmethod
    def read(path):
        if not os.path.exists(path):
            return ""
        with open(path) as f:
            return f.read()

    def found(self):
        return [os.path.basename(r["locations"][0]["physicalLocation"]["artifactLocation"]["uri"])
                for r in self.sarif["runs"][0]["results"]]

    def calls(self):
        with open(os.path.join(self.dir, "calls")) as f:
            return f.read().split()

    def test_old_version_one_job_in_each_process(self):
        done = self.lane()
        self.assertEqual(done.returncode, 0, done.stderr)
        self.assertEqual(self.calls(), ["1"] * 4)
        self.assertEqual(self.found(), self.units)
        self.assertEqual(self.log.count("SCAN_EXIT="), 1)
        self.assertIn("SCAN_EXIT=0", self.log)

    def test_new_version_one_process_and_a_fixed_order(self):
        done = self.lane(native=True)
        self.assertEqual(done.returncode, 0, done.stderr)
        self.assertEqual(self.calls(), ["4"])
        self.assertEqual(self.found(), self.units)

    def test_more_jobs_than_units(self):
        self.units = self.units[:2]
        self.assertEqual(self.lane().returncode, 0)
        self.assertEqual(self.found(), self.units)
        self.assertEqual(self.calls(), ["1"] * 2)

    def refused(self, text, **env):
        for native in (False, True):
            with self.subTest(native=native, env=env):
                done = self.lane(native=native, **env)
                self.assertNotEqual(done.returncode, 0)
                self.assertIn(text, done.stderr)
                self.assertNotIn("SCAN_EXIT=0", self.log)

    def test_a_lost_planted_finding(self):
        self.refused("planted", LOSE="cppcheck_control_0")

    def test_a_unit_that_no_process_checked(self):
        self.refused("unit7.c", SKIP="unit7.c")

    def test_a_process_that_failed(self):
        self.refused("ended with 3", EXIT="3")

    def test_a_process_without_a_result(self):
        self.refused("no result", NO_OUTPUT="1")

    def test_an_empty_database(self):
        self.units = []
        self.refused("no units")


if __name__ == "__main__":
    unittest.main()
