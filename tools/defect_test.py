#!/usr/bin/env python3
"""Tests of tools/defect.py: the edit of the source, and the verdict."""

import pathlib
import subprocess
import sys
import tempfile
import unittest

TOOL = pathlib.Path(__file__).resolve().parent / "defect.py"
if not TOOL.exists():  # in the runfiles of Bazel the test is a copy under another name
    TOOL = pathlib.Path("tools/defect.py").resolve()


def run(*args):
    return subprocess.run([sys.executable, "-I", str(TOOL), *args], capture_output=True, text=True, check=False)


class Plant(unittest.TestCase):
    def plant(self, text, *edits):
        folder = self.enterContext(tempfile.TemporaryDirectory())
        source, out = pathlib.Path(folder, "a.c"), pathlib.Path(folder, "b.c")
        source.write_text(text)
        result = run("plant", str(source), str(out), *edits)
        return result, out.read_text() if out.exists() else None

    def test_one_match_changes(self):
        result, out = self.plant("int a = 1;\nint b = 2;\n", "b = 2", "b = 3")
        self.assertEqual((result.returncode, out), (0, "int a = 1;\nint b = 3;\n"))

    def test_the_edits_apply_in_order(self):
        result, out = self.plant("lock();\nunlock();\n", "unlock();\n", "", "lock();\n", "")
        self.assertEqual((result.returncode, out), (0, ""))

    def test_no_match_fails(self):
        result, out = self.plant("int a = 1;\n", "renamed = 1", "a = 2")
        self.assertEqual((result.returncode, out), (1, None))
        self.assertIn("0 times", result.stderr)
        self.assertIn("renamed = 1", result.stderr)

    def test_two_matches_fail_and_name_the_lines(self):
        result, out = self.plant("f();\ng();\nf();\n", "f();", "h();")
        self.assertEqual((result.returncode, out), (1, None))
        self.assertIn("2 times", result.stderr)
        self.assertIn("lines 1, 3", result.stderr)

    def test_an_overlapping_match_counts(self):
        result, out = self.plant("aaa\n", "aa", "b")
        self.assertEqual((result.returncode, out), (1, None))

    def test_no_change_fails(self):
        result, out = self.plant("int a = 1;\n", "a = 1", "a = 1")
        self.assertEqual((result.returncode, out), (1, None))

    def test_an_empty_text_fails(self):
        result, out = self.plant("int a = 1;\n", "", "int b;")
        self.assertEqual((result.returncode, out), (1, None))

    def test_an_edit_needs_two_texts(self):
        self.assertEqual(self.plant("int a = 1;\n", "a = 1")[0].returncode, 2)

    def test_a_defect_needs_an_edit(self):
        self.assertEqual(self.plant("int a = 1;\n")[0].returncode, 2)


class Judge(unittest.TestCase):
    def judge(self, script, finds):
        folder = self.enterContext(tempfile.TemporaryDirectory())
        program = pathlib.Path(folder, "program")
        program.write_text("#!/bin/sh\n" + script)
        program.chmod(0o755)
        return run("judge", str(program), finds)

    def test_a_failed_check_finds_the_defect(self):
        self.assertEqual(self.judge("echo '  FAIL: the sum is 3'\nexit 1\n", "the sum is 3").returncode, 0)

    def test_a_program_that_passes_missed_the_defect(self):
        result = self.judge("echo '=== Row 1: the sum is 3 ==='\nexit 0\n", "the sum is 3")
        self.assertEqual(result.returncode, 1)
        self.assertIn("MISSED", result.stdout)

    def test_another_failed_check_is_no_proof(self):
        self.assertEqual(self.judge("echo '  FAIL: no file'\nexit 1\n", "the sum is 3").returncode, 1)

    def test_a_row_that_does_not_fail_is_no_proof(self):
        script = "echo '=== Row 1: the sum is 3 ==='\necho '  FAIL: no file'\nexit 1\n"
        self.assertEqual(self.judge(script, "the sum is 3").returncode, 1)

    def test_a_broken_suite_is_no_proof(self):
        self.assertEqual(self.judge("echo '  FAIL: the sum is 3'\nexit 2\n", "the sum is 3").returncode, 1)

    def test_a_signal_in_the_row_finds_the_defect(self):
        script = "echo '=== Row 1: a ==='\necho '=== Row 2: the lock is free ==='\nkill -ALRM $$\n"
        self.assertEqual(self.judge(script, "the lock is free").returncode, 0)
        self.assertEqual(self.judge(script, "Row 1").returncode, 1)

    def test_a_fatal_error_of_the_runtime_in_the_row_finds_the_defect(self):
        for error in ("fatal error: all goroutines are asleep - deadlock!", "panic: index out of range"):
            script = f"echo '=== Row 2: the lock is free ==='\necho '{error}' >&2\nexit 2\n"
            self.assertEqual(self.judge(script, "the lock is free").returncode, 0)
            self.assertEqual(self.judge(script, "Row 1").returncode, 1)

    def test_a_text_that_names_two_lines_is_no_proof(self):
        script = "echo '  FAIL: read 1 of 2'\necho '  FAIL: read 2 of 2'\nexit 1\n"
        self.assertEqual(self.judge(script, "read 2 of").returncode, 0)
        result = self.judge(script, "of 2")
        self.assertEqual(result.returncode, 1)
        self.assertIn("2 different lines", result.stdout)

    def test_a_row_number_that_starts_another_one_is_no_proof(self):
        script = "echo '=== Row 1: a ==='\necho '=== Row 10: b ==='\nkill -ALRM $$\n"
        self.assertEqual(self.judge(script, "Row 1").returncode, 1)
        self.assertEqual(self.judge(script, "Row 10").returncode, 0)

    def test_a_row_can_have_the_text_of_its_check(self):
        script = "echo '=== Row 1: the sum is 3 ==='\necho '  FAIL: the sum is 3'\nexit 1\n"
        self.assertEqual(self.judge(script, "the sum is 3").returncode, 0)

    def test_the_same_check_can_fail_again(self):
        script = "echo '  FAIL: the sum is 3'\necho '  FAIL: the sum is 3'\nexit 1\n"
        self.assertEqual(self.judge(script, "the sum is 3").returncode, 0)

    def test_a_signal_before_the_first_row_is_no_proof(self):
        self.assertEqual(self.judge("kill -SEGV $$\n", "the lock is free").returncode, 1)

    def test_an_empty_text_is_refused(self):
        self.assertEqual(self.judge("echo '  FAIL: x'\nexit 1\n", "").returncode, 2)

    def test_a_program_that_is_not_there_is_no_proof(self):
        self.assertNotEqual(run("judge", "/nonexistent/program", "x").returncode, 0)


if __name__ == "__main__":
    unittest.main()
