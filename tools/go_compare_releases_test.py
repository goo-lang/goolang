#!/usr/bin/env python3
"""Unit test of tools/go_compare_releases.py. A function stands in for the compiler and
valgrind, so it needs neither. release-search-probe runs the real ones."""
import importlib.util
import os
import sys
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
# By path, for the reason given in gen_probe_targets_test.py.
_spec = importlib.util.spec_from_file_location(
    "go_compare_releases", os.path.join(HERE, "go_compare_releases.py"))
r = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(r)

READ = {"invalid read"}


def needs(first, last, kinds=frozenset(READ)):
    """A program that fails when the releases `first` and `last` are both present."""
    return lambda a, b: set(kinds) if a <= first and last <= b else set()


class Find(unittest.TestCase):
    def test_each_single_release_and_each_pair(self):
        for total in range(1, 13):
            for last in range(1, total + 1):
                for first in range(1, last + 1):
                    self.assertEqual(r.find(total, needs(first, last)), (first, last, READ))

    def test_the_number_of_steps_is_small(self):
        ranges = []

        def failure(first, last):
            ranges.append((first, last))
            return needs(40, 90)(first, last)

        self.assertEqual(r.find(111, failure)[:2], (40, 90))
        # Two ends, 7 steps for each part, and 4 ranges three times each for the proof.
        self.assertLessEqual(len(ranges), 2 + 7 + 7 + 4 * r.PROOF_RUNS)

    def test_a_program_that_does_not_fail(self):
        with self.assertRaises(r.AllPass):
            r.find(5, lambda first, last: set())

    def test_no_release_at_all(self):
        with self.assertRaises(r.AllPass):
            r.find(0, lambda first, last: set())

    def test_a_failure_with_no_release_in_the_program(self):
        with self.assertRaisesRegex(r.NoAnswer, "also fails with no release"):
            r.find(5, lambda first, last: set(READ))

    def test_another_kind_of_failure_stops_the_search(self):
        # Two defects: release 9 gives a wrong output, and 1..5 has an invalid read.
        def failure(first, last):
            if first <= 9 <= last:
                return {"output"}
            return set(READ) if first <= 5 <= last else set()

        with self.assertRaisesRegex(r.NoAnswer, "invalid read.*two defects"):
            r.find(12, failure)

    def test_one_common_kind_is_the_same_failure(self):
        # All releases: the freed string is printed, and then it is released again.
        def failure(first, last):
            if not first <= 2 <= last:
                return set()
            return {"invalid read", "reference count 0"} if last >= 4 else set(READ)

        self.assertEqual(r.find(4, failure)[:2], (2, 2))

    def test_a_result_that_changes_is_no_result(self):
        # The proof runs 1..3 again, and now it passes.
        seen = []

        def failure(first, last):
            seen.append((first, last))
            return set(READ) if first <= 3 <= last and seen.count((1, 3)) < 3 else set()

        with self.assertRaisesRegex(r.NoAnswer, "not the same each time"):
            r.find(4, failure)


class Judge(unittest.TestCase):
    OK = r.Outcome(0, b"ab\n", "", "")

    def kinds(self, **changes):
        return r.kinds_of_failure(self.OK._replace(**changes), self.OK)

    def test_an_equal_run_passes(self):
        self.assertEqual(self.kinds(), set())

    def test_each_kind(self):
        log = "==7== Invalid {} of size 8\n==7==    at 0x40: main\n"
        self.assertEqual(self.kinds(valgrind=log.format("read")), {"invalid read"})
        self.assertEqual(self.kinds(valgrind=log.format("write")), {"invalid write"})
        self.assertEqual(self.kinds(valgrind="==7== Invalid free() / delete / delete[] / realloc()\n"),
                         {"invalid free"})
        self.assertEqual(
            self.kinds(valgrind="==7== Syscall param write(buf) points to unaddressable byte(s)\n"),
            {"invalid memory in a system call"})
        self.assertEqual(self.kinds(status=2), {"exit status"})
        self.assertEqual(self.kinds(status=None), {"time limit"})
        self.assertEqual(self.kinds(stdout=b"a"), {"output"})
        self.assertEqual(
            self.kinds(status=2, stderr="panic: release of an object with reference count 0\n"),
            {"reference count 0", "exit status"})

    def test_a_leak_and_an_uninitialised_value_are_no_failure(self):
        self.assertEqual(self.kinds(
            valgrind="==7== 8 bytes in 1 blocks are definitely lost in loss record 1 of 1\n"
                     "==7== Conditional jump or move depends on uninitialised value(s)\n"), set())

    def test_a_program_can_stop_with_a_panic(self):
        stop = self.OK._replace(status=2, stderr="panic: index 3 >= length 2")
        self.assertEqual(r.kinds_of_failure(stop, stop), set())


class Baseline(unittest.TestCase):
    """The two runs with GOO_ARC_RELEASE=0."""
    OK = r.Outcome(0, b"ab\n", "", "")

    def test_two_equal_runs_pass(self):
        r.check_baseline(self.OK, self.OK)
        stop = self.OK._replace(status=2, stderr="panic: index 3 >= length 2")
        r.check_baseline(stop, stop)

    def test_a_failure_is_not_caused_by_a_release(self):
        bad = self.OK._replace(valgrind="==7== Invalid read of size 8\n")
        with self.assertRaisesRegex(r.NoAnswer, "GOO_ARC_RELEASE=0: invalid read"):
            r.check_baseline(bad, bad)

    def test_a_signal_is_a_failure(self):
        # For example an instruction that valgrind does not know.
        dead = self.OK._replace(status=-4)
        with self.assertRaisesRegex(r.NoAnswer, "GOO_ARC_RELEASE=0: signal 4"):
            r.check_baseline(dead, dead)

    def test_a_program_that_prints_the_time(self):
        with self.assertRaisesRegex(r.NoAnswer, "two runs of the program are different"):
            r.check_baseline(self.OK, self.OK._replace(stdout=b"cd\n"))


class Valgrind(unittest.TestCase):
    def test_the_stack_limit_is_only_for_the_simulator(self):
        # Without --sim, a local array can be larger than this limit.
        limit = [a for a in r.valgrind_command(simulated=True) if "max-stackframe" in a]
        self.assertEqual(len(limit), 1)
        self.assertLess(int(limit[0].split("=")[1]), 256 * 1024)
        self.assertFalse([a for a in r.valgrind_command(simulated=False) if "stackframe" in a])


class Rows(unittest.TestCase):
    ROWS = ["1\tp.goo\t3\tmain\ts\tscope exit", "2\tp.goo\t4\tmain\t-\tstring operand"]

    def test_other_output_of_the_compiler_is_no_row(self):
        # goo -v writes its phases to stdout.
        self.assertEqual(r.rows_of("\n".join(["Phase 1: Lexing", *self.ROWS, "Done"])), self.ROWS)
        self.assertEqual(r.rows_of(""), [])

    def test_a_list_with_a_gap_is_refused(self):
        with self.assertRaisesRegex(r.NoAnswer, "numbers"):
            r.rows_of(self.ROWS[1])


class Report(unittest.TestCase):
    ROWS = [f"{n}\tp.goo\t{n + 10}\tmain\tx{n}\tscope exit" for n in range(1, 6)]

    def test_one_release(self):
        text = r.report(self.ROWS, 2, 2, READ)
        self.assertIn("One release is sufficient", text)
        self.assertIn("2  p.goo:12  main  x2  scope exit", text)

    def test_two_releases_say_that_one_can_be_correct(self):
        text = r.report(self.ROWS, 2, 5, READ)
        self.assertIn("x2", text)
        self.assertIn("x5", text)
        self.assertNotIn("x3", text)
        self.assertIn("One of them can be correct", text)


if __name__ == "__main__":
    sys.exit(unittest.main())
