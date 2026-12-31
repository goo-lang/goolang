#!/usr/bin/env python3
"""Unit test of tools/family_ci.py. A stub stands in for family_parity.sh, so no Bazel runs."""
import datetime
import importlib.util
import json
import os
import shutil
import signal
import subprocess
import sys
import tempfile
import time
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
TOOL = os.path.join(HERE, "family_ci.py")
# By path, for the reason given in gen_probe_targets_test.py.
_spec = importlib.util.spec_from_file_location("family_ci", TOOL)
fc = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(fc)

# The stub reads its behaviour from the tree that holds it, as the real script
# does, so a base worktree behaves as the base commit says.
STUB = r"""#!/usr/bin/env bash
root="$(cd "$(dirname "$0")/.." && pwd)"
[ "$2" = --bazel-only ] || exit 64
only=""; [ "$3" != --only ] || only=",$4,"
f="$root/behaviour/$1"
[ -r "$f" ] || { echo "family_parity: TOOL FAILURE family '$1' has no gate" >&2; exit 2; }
# The gates of the family that this call checks, with one PASS line for each.
pass_lines() {
    awk -F'\t' -v f="$1" -v only="$only" '$2 == f && $4 != "-" && (only == "" || index(only, "," $1 ",")) \
        {print "PASS " $1 ": x"}' "$root/tools/families.tsv"
}
wanted() { [ -z "$only" ] || [[ "$only" == *",$1,"* ]]; }
. "$f"
"""

GREEN = 'pass_lines "$1"\necho "family_parity: family=$1 pass=1 fail=0 skipped=0"\n'


def red(*gates, count=None):
    """The gates fail, each one only in a call that checks it."""
    lines = "n=0\n" + "".join(
        f'if wanted {g}; then echo "FAIL {g}: not red under its control (bazel=green)"; n=$((n+1)); fi\n'
        for g in gates)
    n = "$n" if count is None else count
    return lines + (f'echo "family_parity: family=$1 pass=0 fail={n} skipped=0"\n'
                    '[ "$n" -eq 0 ] || exit 1\npass_lines "$1"\n')


FAMILIES = {"alpha": ["a1", "a2"], "beta beta (x)": ["b1"], "gamma": ["g1"]}


class Repo:
    def __init__(self, test):
        self.tmp = tempfile.mkdtemp(prefix="family-ci-test.")
        test.addCleanup(shutil.rmtree, self.tmp, True)
        self.root = os.path.join(self.tmp, "repo")
        self.out = os.path.join(self.tmp, "out")
        os.makedirs(os.path.join(self.root, "tools"))
        os.makedirs(os.path.join(self.root, "behaviour"))
        self.env = {k: v for k, v in os.environ.items() if not k.startswith(("GIT_", "GITHUB_", "FP_"))}
        self.env.update(GIT_CONFIG_GLOBAL=os.devnull, GIT_CONFIG_NOSYSTEM="1",
                        GIT_AUTHOR_NAME="t", GIT_AUTHOR_EMAIL="t@example.invalid",
                        GIT_COMMITTER_NAME="t", GIT_COMMITTER_EMAIL="t@example.invalid")
        self.write("tools/family_parity.sh", STUB, 0o755)
        self.families(FAMILIES)
        self.quarantine([])
        self.write("tools/family_times.tsv", "family\tseconds\nalpha\t30\ngamma\t10\n")
        for name in FAMILIES:
            self.behaviour(name, GREEN)
        self.git("init", "-q")
        self.base = self.commit()

    def write(self, path, text, mode=0o644):
        full = os.path.join(self.root, path)
        with open(full, "w") as f:
            f.write(text)
        os.chmod(full, mode)

    def families(self, families, uncontrolled=("m1",)):
        rows = "".join(f"{g}\t{f}\t//t:{g}\ttools/teeth/{g}.patch\n"
                       for f, gates in families.items() for g in gates)
        self.write("tools/families.tsv",
                   "gate\tfamily\tbazel_target\tred_control\n" + rows
                   + "".join(f"{g}\tmake only\t-\t-\n" for g in uncontrolled))

    def quarantine(self, rows):
        self.write("tools/family_quarantine.tsv",
                   "gate\tissue\tadded\tlast_day\treason\n" + "".join("\t".join(r) + "\n" for r in rows))

    def behaviour(self, family, text):
        self.write("behaviour/" + family, text)

    def git(self, *args):
        return subprocess.run(["git", "-C", self.root, *args], env=self.env, check=True,
                              capture_output=True, text=True).stdout.strip()

    def commit(self):
        self.git("add", "-A")
        self.git("commit", "-q", "--allow-empty", "-m", "c")
        return self.git("rev-parse", "HEAD")

    def tool(self, *args, event=None):
        env = dict(self.env)
        if event:
            env["GITHUB_EVENT_NAME"] = event
        return subprocess.run([sys.executable, TOOL, "--root", self.root, *args], env=env,
                              capture_output=True, text=True)

    def run_parts(self, parts=2, event=None, base=True):
        extra = ["--base", self.base] if base else []
        return [self.tool("run", "--part", str(i), "--parts", str(parts), "--out", self.out, *extra,
                          event=event).returncode for i in range(1, parts + 1)]

    def report(self, parts=2, base=None):
        extra = ["--base", base] if base else []
        return self.tool("report", self.out, "--parts", str(parts), *extra)

    def states(self, parts=2):
        found = {}
        for i in range(1, parts + 1):
            with open(os.path.join(self.out, f"part-{i}-of-{parts}.json")) as f:
                for entry in json.load(f)["families"]:
                    found[entry["family"]] = entry["state"]
        return found


def day(offset):
    return (datetime.date.today() + datetime.timedelta(days=offset)).isoformat()


class Plan(unittest.TestCase):
    def test_longest_first_and_median_for_an_unknown_family(self):
        times = {"a": 100, "b": 60, "c": 50, "d": 10}
        parts = fc.plan(["a", "b", "c", "d", "new"], times, 2)
        # "new" gets the median, 55, so the order is a, b, new, c, d.
        self.assertEqual(parts, [["a", "c"], ["b", "new", "d"]])

    def test_the_order_of_the_input_does_not_matter(self):
        names = ["a", "b", "c", "d", "e"]
        self.assertEqual(fc.plan(names, {}, 3), fc.plan(names[::-1], {}, 3))

    def test_the_parts_hold_each_family_of_the_repository_once(self):
        families = fc.migrated_families(os.path.join(HERE, "families.tsv"))
        times = fc.read_times(os.path.join(HERE, "family_times.tsv"))
        self.assertGreaterEqual(len(families), 55)
        held = [f for part in fc.plan(list(families), times, 4) for f in part]
        self.assertEqual(sorted(held), sorted(families))
        held = [f for part in fc.plan(list(families) + ["new family"], times, 4) for f in part]
        self.assertIn("new family", held)


class Divide(unittest.TestCase):
    """A long family that more than one part checks."""

    GATES = ["a1", "a2", "a3", "a4", "a5"]

    def repo(self):
        repo = Repo(self)
        repo.families(dict(FAMILIES, alpha=self.GATES))
        repo.write("tools/family_times.tsv", "family\tseconds\tpieces\nalpha\t60\t2\ngamma\t10\t1\n")
        repo.base = repo.commit()
        return repo

    def test_the_pieces_hold_each_gate_once(self):
        units = fc.divide({"alpha": self.GATES, "gamma": ["g1"]}, {"alpha": 2})
        self.assertEqual({name: (u.family, u.gates) for name, u in units.items()},
                         {"alpha (1 of 2)": ("alpha", ["a1", "a3", "a5"]),
                          "alpha (2 of 2)": ("alpha", ["a2", "a4"]), "gamma": ("gamma", ["g1"])})

    def test_a_piece_needs_a_gate(self):
        with self.assertRaises(fc.ToolError):
            fc.divide({"gamma": ["g1"]}, {"gamma": 2})

    def test_the_time_of_a_piece_is_its_share(self):
        units = fc.divide({"alpha": self.GATES, "gamma": ["g1"]}, {"alpha": 2})
        times = fc.unit_times(units, {"alpha": 60, "gamma": 10})
        self.assertEqual(times, {"alpha (1 of 2)": 30, "alpha (2 of 2)": 30, "gamma": 10})

    def test_all_green(self):
        repo = self.repo()
        self.assertEqual(repo.run_parts(), [0, 0])
        result = repo.report()
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertEqual(repo.states(), {"alpha (1 of 2)": "PASS", "alpha (2 of 2)": "PASS",
                                         "beta beta (x)": "PASS", "gamma": "PASS"})

    def test_a_red_gate_turns_only_its_piece_red(self):
        repo = self.repo()
        repo.behaviour("alpha", red("a2"))
        repo.commit()
        repo.run_parts(event="merge_group")
        self.assertEqual(repo.states()["alpha (1 of 2)"], "PASS")
        self.assertEqual(repo.states()["alpha (2 of 2)"], "FAIL")
        self.assertIn("./tools/family_parity.sh alpha --bazel-only --only a2", repo.report().stdout)

    def test_a_gate_that_moved_to_another_piece_is_compared_by_name(self):
        repo = self.repo()
        repo.behaviour("alpha", red("a4"))
        repo.families(dict(FAMILIES, alpha=["a2", "a3", "a4", "a5"]))
        repo.base = repo.commit()
        repo.families(dict(FAMILIES, alpha=self.GATES))
        repo.commit()
        repo.run_parts(event="merge_group")
        self.assertEqual(repo.states()["alpha (2 of 2)"], "BROKEN ON MAIN")

    def test_the_repository_divides_its_longest_family(self):
        families = fc.migrated_families(os.path.join(HERE, "families.tsv"))
        times = os.path.join(HERE, "family_times.tsv")
        units = fc.divide(families, fc.read_pieces(times))
        self.assertEqual(sorted(g for u in units.values() for g in u.gates),
                         sorted(g for gates in families.values() for g in gates))
        self.assertGreater(len(units), len(families))


class RunAndReport(unittest.TestCase):
    def test_a_gate_with_no_verdict_is_a_failure(self):
        repo = Repo(self)
        repo.behaviour("alpha", 'echo "PASS a1: x"\necho "family_parity: family=$1 pass=1 fail=0 skipped=0"\n')
        repo.run_parts()
        self.assertEqual(repo.states()["alpha"], "FAIL")
        self.assertIn("a2", repo.report().stdout)

    def test_all_green(self):
        repo = Repo(self)
        self.assertEqual(repo.run_parts(), [0, 0])
        result = repo.report()
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertEqual(repo.states(), dict.fromkeys(FAMILIES, "PASS"))
        self.assertIn("make only", result.stdout)

    def test_a_stale_patch_turns_only_its_family_red(self):
        repo = Repo(self)
        repo.behaviour("alpha", red("a2"))
        repo.commit()
        self.assertEqual(sorted(repo.run_parts(event="pull_request")), [0, 1])
        result = repo.report()
        self.assertEqual(result.returncode, 1)
        self.assertEqual(repo.states(), {"alpha": "FAIL", "beta beta (x)": "PASS", "gamma": "PASS"})
        self.assertEqual(result.stdout.count("::error"), 1)
        for text in ("tools/teeth/a2.patch", "./tools/family_parity.sh alpha --bazel-only",
                     "Refresh the patch", "Repair the gate", "family_quarantine.tsv"):
            self.assertIn(text, result.stdout)

    def test_the_run_does_not_stop_at_the_first_failure(self):
        repo = Repo(self)
        for name, gates in FAMILIES.items():
            repo.behaviour(name, red(gates[0]))
        repo.run_parts(parts=1)
        self.assertEqual(repo.states(parts=1), dict.fromkeys(FAMILIES, "FAIL"))

    def test_the_same_defect_on_the_base_is_broken_on_main(self):
        repo = Repo(self)
        repo.behaviour("beta beta (x)", red("b1"))
        repo.base = repo.commit()
        repo.commit()
        self.assertEqual(repo.run_parts(event="pull_request"), [0, 0])
        result = repo.report()
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertEqual(repo.states()["beta beta (x)"], "BROKEN ON MAIN")
        self.assertIn("::warning", result.stdout)
        self.assertEqual(repo.git("worktree", "list").count("\n"), 0)

    def test_which_events_compare_with_the_base(self):
        repo = Repo(self)
        repo.behaviour("gamma", red("g1"))
        repo.base = repo.commit()
        for event, state in (("pull_request", "BROKEN ON MAIN"), ("merge_group", "BROKEN ON MAIN"),
                             ("push", "FAIL"), ("schedule", "FAIL")):
            with self.subTest(event=event):
                repo.run_parts(event=event)
                self.assertEqual(repo.states()["gamma"], state)

    def test_the_base_tree_is_next_to_the_results(self):
        repo = Repo(self)
        repo.behaviour("gamma", 'echo "tree=$root"\n' + red("g1"))
        repo.base = repo.commit()
        done = repo.tool("run", "--part", "1", "--parts", "1", "--out", repo.out, "--base", repo.base,
                         event="pull_request")
        trees = [line[len("tree="):] for line in done.stdout.splitlines() if line.startswith("tree=")]
        self.assertEqual(len(trees), 2, done.stdout)
        self.assertEqual(os.path.commonpath([trees[1], repo.out]), repo.out)
        self.assertEqual(os.listdir(repo.out), ["part-1-of-1.json"])

    def test_a_run_that_compares_needs_the_base(self):
        repo = Repo(self)
        for event in ("pull_request", "merge_group"):
            with self.subTest(event=event):
                self.assertEqual(repo.run_parts(event=event, base=False), [2, 2])

    def test_a_gate_that_the_base_does_not_have_is_a_failure(self):
        repo = Repo(self)
        repo.behaviour("alpha", red("a1"))
        repo.base = repo.commit()
        repo.families(dict(FAMILIES, alpha=["a1", "a2", "a3"]))
        repo.behaviour("alpha", red("a1", "a3"))
        repo.commit()
        repo.run_parts(event="pull_request")
        self.assertEqual(repo.states()["alpha"], "FAIL")

    def test_a_base_run_that_the_tool_fails_is_not_broken_on_main(self):
        repo = Repo(self)
        repo.behaviour("gamma", 'echo "FAIL g1: x"\nexit 2\n')
        repo.base = repo.commit()
        repo.behaviour("gamma", red("g1"))
        repo.commit()
        repo.run_parts(event="pull_request")
        self.assertEqual(repo.states()["gamma"], "FAIL")

    def test_a_quarantined_gate_does_not_block(self):
        repo = Repo(self)
        repo.behaviour("alpha", red("a1"))
        repo.quarantine([("a1", "#7", day(0), day(14), "unstable"), ("g1", "#8", day(0), day(1), "x")])
        repo.commit()
        self.assertEqual(repo.run_parts(), [0, 0])
        result = repo.report()
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertEqual(repo.states()["alpha"], "QUARANTINED")
        self.assertIn("#7", result.stdout)
        self.assertIn("g1 passed. Remove its row", result.stdout)

    def test_each_failed_gate_needs_a_row(self):
        repo = Repo(self)
        repo.quarantine([("a1", "#7", day(0), day(14), "unstable")])
        for behaviour in (red("a1", "a2"), red("a1", count=2), "echo 'FAIL a1: x'\nexit 2\n",
                          "echo 'FAIL a1: x'\nexit 139\n", "exit 1\n",
                          red("a1").replace("exit 1", "exit 2")):
            with self.subTest(behaviour=behaviour):
                repo.behaviour("alpha", behaviour)
                repo.run_parts()
                self.assertEqual(repo.states()["alpha"], "FAIL")
                self.assertEqual(repo.report().returncode, 1)

    def test_a_tree_that_keeps_a_defect_gives_no_more_passes(self):
        repo = Repo(self)
        repo.behaviour("alpha", "echo 'family_parity: CANNOT REVERT x.patch' >&2\nexit 2\n")
        repo.run_parts(parts=1)
        self.assertEqual(repo.states(parts=1), dict.fromkeys(FAMILIES, "FAIL"))

    def test_an_absent_or_damaged_part_is_a_failure(self):
        repo = Repo(self)
        repo.run_parts()
        path = os.path.join(repo.out, "part-2-of-2.json")
        for text in ("{", "[]", '{"part": 2, "parts": 2, "complete": true, "families": [1]}'):
            with open(path, "w") as f:
                f.write(text)
            self.assertEqual(repo.report().returncode, 1, text)
        os.remove(path)
        result = repo.report()
        self.assertEqual(result.returncode, 1)
        self.assertIn("part 2 of 2", result.stdout)

    def test_a_family_with_no_result_is_a_failure(self):
        repo = Repo(self)
        repo.run_parts()
        repo.families(dict(FAMILIES, delta=["d1"]))
        result = repo.report()
        self.assertEqual(result.returncode, 1)
        self.assertIn("delta", result.stdout)

    def test_no_report_at_all_is_a_failure(self):
        self.assertEqual(Repo(self).report().returncode, 1)

    def test_a_part_that_is_stopped_is_a_failure(self):
        repo = Repo(self)
        repo.behaviour("gamma", "sleep 60\n")
        proc = subprocess.Popen([sys.executable, TOOL, "--root", repo.root, "run", "--part", "1",
                                 "--parts", "1", "--out", repo.out], env=repo.env,
                                stdout=subprocess.DEVNULL, start_new_session=True)
        path = os.path.join(repo.out, "part-1-of-1.json")
        limit = time.monotonic() + 30
        # alpha and beta have results when gamma starts to sleep.
        while time.monotonic() < limit:
            if os.path.exists(path):
                with open(path) as f:
                    if len(json.load(f)["families"]) == 2:
                        break
            time.sleep(0.05)
        os.killpg(proc.pid, signal.SIGKILL)
        proc.wait()
        result = repo.report(parts=1)
        self.assertEqual(result.returncode, 1)
        self.assertIn("did not complete", result.stdout)


class Uncontrolled(unittest.TestCase):
    """The gates that no red control checks. They must be in the summary, not only in a log."""

    def test_the_summary_counts_and_names_them(self):
        repo = Repo(self)
        repo.run_parts()
        result = repo.report()
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertIn("Gates: 5, with a red control: 4, SKIP: 1.", result.stdout)
        self.assertIn("SKIP (no red control): m1", result.stdout)

    def test_no_change_gives_no_warning(self):
        repo = Repo(self)
        repo.run_parts()
        result = repo.report(base=repo.base)
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertIn("SKIP: 1. The base has 1.", result.stdout)
        self.assertNotIn("::warning", result.stdout)

    def test_a_new_one_is_a_warning_also_when_the_count_does_not_change(self):
        repo = Repo(self)
        repo.families(FAMILIES, uncontrolled=("m2",))
        repo.run_parts()
        result = repo.report(base=repo.base)
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertIn("SKIP: 1. The base has 1.", result.stdout)
        self.assertIn("New SKIP: m2", result.stdout)
        self.assertEqual(result.stdout.count("::warning"), 1)

    def test_a_gate_that_loses_its_control_is_a_warning(self):
        repo = Repo(self)
        repo.families(dict(FAMILIES, alpha=["a1"]), uncontrolled=("m1", "a2"))
        repo.run_parts()
        result = repo.report(base=repo.base)
        self.assertIn("New SKIP: a2", result.stdout)
        self.assertIn("SKIP: 2. The base has 1.", result.stdout)

    def test_a_base_that_git_cannot_read_is_a_tool_failure(self):
        repo = Repo(self)
        repo.run_parts()
        result = repo.report(base="0" * 40)
        self.assertEqual(result.returncode, 2)
        self.assertIn("::error::family_ci: ", result.stdout)


class Quarantine(unittest.TestCase):
    def check(self, row, *args):
        repo = Repo(self)
        repo.quarantine([row])
        return repo.tool("quarantine", *args).returncode

    def test_a_good_row(self):
        self.assertEqual(self.check(("a1", "#7", day(0), day(14), "why"), "--nightly"), 0)

    def test_bad_rows(self):
        for row in (("a1", "", day(0), day(1), "why"), ("a1", "#7", day(0), "", "why"),
                    ("a1", "#7", day(0), day(15), "why"), ("a1", "#7", day(0), day(-1), "why"),
                    ("a1", "#7", day(30), day(31), "why"), ("nosuch", "#7", day(0), day(1), "why"),
                    ("a1", "#7", day(0), day(1), ""), ("a1", "#7", day(0), day(1))):
            with self.subTest(row=row):
                self.assertEqual(self.check(row), 1)

    def test_an_expired_row_fails_the_nightly_only(self):
        row = ("a1", "#7", day(-20), day(-10), "why")
        self.assertEqual(self.check(row), 0)
        self.assertEqual(self.check(row, "--nightly"), 1)

    def test_a_bad_file_fails_the_report(self):
        repo = Repo(self)
        repo.quarantine([("nosuch", "#7", day(0), day(1), "why")])
        repo.run_parts()
        self.assertEqual(repo.report().returncode, 1)

    def test_the_file_of_the_repository_is_valid(self):
        rows, errors = fc.read_quarantine(os.path.join(HERE, "family_quarantine.tsv"),
                                          os.path.join(HERE, "families.tsv"))
        self.assertEqual(errors, [])


if __name__ == "__main__":
    unittest.main()
