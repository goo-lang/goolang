#!/usr/bin/env python3
"""Unit test of tools/ci_shard.py. A stub stands in for bazel, so no build runs."""
import importlib.util
import json
import os
import shutil
import subprocess
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
TOOL = os.path.join(HERE, "ci_shard.py")
_spec = importlib.util.spec_from_file_location("ci_shard", TOOL)
cs = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(cs)

# //a:lib is no test, and //a:t9 is a test that the sanitizer does not run.
TARGETS = ["//a:lib"] + [f"//a:t{i}" for i in range(10)]
TESTS = [f"//a:t{i}" for i in range(9)]
STUB = """#!/usr/bin/env bash
[ "$1" = query ] || exit 64
case "$2" in
    "tests("*) printf '%s\\n' {tests} ;;
    *) printf '%s\\n' {targets} ;;
esac
exit {status}
"""


class Shards:
    def __init__(self, test, weights="1,1", tests=TESTS, targets=TARGETS, status=0):
        self.dir = tempfile.mkdtemp(prefix="ci-shard-test.")
        test.addCleanup(shutil.rmtree, self.dir, True)
        self.weights = weights
        self.bazel(tests, targets, status)

    def bazel(self, tests, targets, status=0):
        path = os.path.join(self.dir, "bazel")
        with open(path, "w") as f:
            f.write(STUB.format(tests=" ".join(tests), targets=" ".join(targets), status=status))
        os.chmod(path, 0o755)

    def tool(self, *args):
        env = {k: v for k, v in os.environ.items() if not k.startswith("GITHUB_")}
        env["BAZEL"] = os.path.join(self.dir, "bazel")
        return subprocess.run([sys.executable, TOOL, *args], env=env, capture_output=True, text=True)

    def plan(self, shard, suite="asan", extra=()):
        return self.tool("plan", suite, "--shard", str(shard), "--weights", self.weights, "--out", self.dir, *extra)

    def targets(self, shard):
        with open(os.path.join(self.dir, f"targets-{shard}.txt")) as f:
            return f.read().split()

    def result(self, shard, change=None):
        path = os.path.join(self.dir, f"shard-{shard}.json")
        with open(path) as f:
            result = json.load(f)
        if change:
            change(result)
            with open(path, "w") as f:
                json.dump(result, f)
        return result

    def run(self, shard, status="PASSED", drop=()):
        """Bazel ran the tests of the shard: its events, then `record`."""
        path = os.path.join(self.dir, f"events-{shard}.json")
        with open(path, "w") as f:
            f.write('{"id":{"started":{}}}\n')
            for label in self.targets(shard):
                if label in TESTS and label not in drop:
                    f.write(json.dumps({"id": {"testSummary": {"label": label}},
                                        "testSummary": {"overallStatus": status}}) + "\n")
        return self.tool("record", "--shard", str(shard), "--out", self.dir, "--events", path)

    def all_green(self):
        for shard in range(1, len(self.weights.split(",")) + 1):
            for step in (self.plan(shard), self.run(shard)):
                assert step.returncode == 0, step.stdout + step.stderr
        return self

    def check(self):
        return self.tool("check", self.dir)


class Divide(unittest.TestCase):
    def test_each_label_is_in_one_shard(self):
        shards = [cs.divide(TARGETS, [1, 1, 1], i) for i in (1, 2, 3)]
        self.assertEqual(sorted(sum(shards, [])), sorted(TARGETS))
        self.assertLessEqual(max(map(len, shards)) - min(map(len, shards)), 1)

    def test_a_weight_is_a_share(self):
        labels = [f"//b:t{i:03}" for i in range(100)]
        self.assertEqual([len(cs.divide(labels, [3, 2], i)) for i in (1, 2)], [60, 40])

    def test_the_order_of_the_input_does_not_matter(self):
        self.assertEqual(cs.divide(TARGETS, [1, 2], 2), cs.divide(TARGETS[::-1], [1, 2], 2))

    def test_the_first_target_is_in_shard_1_for_each_weight(self):
        for label in TARGETS:
            for weights in ([1, 1], [1, 4], [3, 2], [1, 1, 1]):
                with self.subTest(label=label, weights=weights):
                    shards = [cs.divide(TARGETS, weights, i + 1, label) for i in range(len(weights))]
                    self.assertIn(label, shards[0])
                    self.assertEqual(sorted(sum(shards, [])), sorted(TARGETS))


class PlanAndCheck(unittest.TestCase):
    def failure(self, shards, text):
        result = shards.check()
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn(text, result.stdout)
        self.assertIn("::error::", result.stdout)

    def test_all_green(self):
        for weights in ("1", "1,1", "3,2", "1,1,1"):
            with self.subTest(weights=weights):
                result = Shards(self, weights).all_green().check()
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                self.assertIn("9 of 9 tests ran", result.stdout)

    def test_the_targets_of_the_shards_are_all_targets(self):
        shards = Shards(self).all_green()
        self.assertEqual(sorted(shards.targets(1) + shards.targets(2)), sorted(TARGETS))

    def test_a_test_that_did_not_run(self):
        shards = Shards(self).all_green()
        dropped = next(t for t in shards.targets(2) if t in TESTS)
        shards.run(2, drop=(dropped,))
        self.failure(shards, f"did not run: {dropped}")

    def test_a_test_that_the_query_does_not_expect(self):
        """The tag filter of .bazelrc and the tags of the suite are not equal."""
        shards = Shards(self).all_green()
        for shard in (1, 2):
            shards.result(shard, lambda r: r["tests"].remove("//a:t3"))
        self.failure(shards, "ran, but the query does not expect it: //a:t3")

    def test_a_test_that_did_not_pass(self):
        for status in ("FAILED", "FLAKY", "NO_STATUS"):
            with self.subTest(status=status):
                shards = Shards(self).all_green()
                shards.run(1, status=status)
                self.failure(shards, status)

    def test_a_target_in_two_shards_or_in_none(self):
        shards = Shards(self).all_green()
        moved = shards.result(1)["targets"][0]
        shards.result(2, lambda r: r["targets"].append(moved))
        self.failure(shards, f"in more than one shard: {moved}")
        shards = Shards(self).all_green()
        shards.result(1, lambda r: r["targets"].pop(0))
        self.failure(shards, "in no shard: ")

    def test_an_absent_shard(self):
        shards = Shards(self).all_green()
        os.remove(os.path.join(shards.dir, "shard-2.json"))
        self.failure(shards, "shard 2 of 2 gave no result")

    def test_a_shard_that_did_not_record(self):
        shards = Shards(self)
        shards.plan(1), shards.plan(2), shards.run(1)
        self.failure(shards, "shard 2 of 2 recorded no tests")

    def test_no_result_at_all(self):
        self.failure(Shards(self), "no shard gave a result")

    def test_a_damaged_result(self):
        for text in ("{", "[]", "{}"):
            with self.subTest(text=text):
                shards = Shards(self).all_green()
                with open(os.path.join(shards.dir, "shard-1.json"), "w") as f:
                    f.write(text)
                self.failure(shards, "shard-1.json")

    def test_shards_of_different_plans(self):
        shards = Shards(self).all_green()
        shards.weights = "3,2"
        shards.plan(2), shards.run(2)
        self.failure(shards, "different")
        shards = Shards(self).all_green()
        shards.bazel(TESTS, TARGETS + ["//a:new"])
        shards.plan(2), shards.run(2)
        self.failure(shards, "different")

    def test_a_query_that_fails_or_finds_nothing(self):
        for shards in (Shards(self, status=3), Shards(self, tests=[]), Shards(self, targets=[])):
            result = shards.plan(1)
            self.assertEqual(result.returncode, 2, result.stdout)
            self.assertFalse(os.path.exists(os.path.join(shards.dir, "targets-1.txt")))

    def test_a_shard_that_the_weights_do_not_have(self):
        for shard, weights in ((0, "1,1"), (3, "1,1"), (1, "0,1"), (1, "x")):
            with self.subTest(shard=shard, weights=weights):
                self.assertEqual(Shards(self, weights).plan(shard).returncode, 2)

    def test_the_first_target_from_the_command(self):
        shards = Shards(self, "1,4")
        for shard in (1, 2):
            self.assertEqual(shards.plan(shard, extra=("--first", "//a:t7")).returncode, 0)
        self.assertIn("//a:t7", shards.targets(1))
        self.assertNotIn("//a:t7", shards.targets(2))

    def test_a_first_target_that_the_suite_does_not_have(self):
        # A renamed target must not lose its place with no message.
        done = Shards(self).plan(1, extra=("--first", "//a:renamed"))
        self.assertEqual(done.returncode, 2)
        self.assertIn("//a:renamed", done.stdout)

    def test_events_that_no_file_holds(self):
        shards = Shards(self)
        shards.plan(1)
        done = shards.tool("record", "--shard", "1", "--out", shards.dir, "--events", shards.dir + "/none")
        self.assertEqual(done.returncode, 2)


if __name__ == "__main__":
    unittest.main()
